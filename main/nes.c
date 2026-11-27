#include "nes.h"

#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdatomic.h>
#include <strings.h>
#include "nes_core.h"
#include "esp_attr.h"
#include "esp_heap_caps.h"
#include "esp_littlefs.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#define LZ4_STATIC_LINKING_ONLY
#include "lz4/lz4.h"

#define MAX_GAMES 128
#define MAX_NAME (CONFIG_LITTLEFS_OBJ_NAME_LEN - sizeof(".nes"))
#define MAX_ROM (1024 * 1024)
#define FRAME_PACKET (NES_PIXELS + 1)

typedef struct {
    char title[MAX_NAME + 1];
    bool local;
} game_t;

EXT_RAM_BSS_ATTR static game_t games[MAX_GAMES];
static size_t game_count;
static SemaphoreHandle_t frame_lock;
static uint8_t *frame_slots[3];
static int writing_slot, latest_slot = -1, reading_slot = -1;
static LZ4_stream_t *compression;
static uint32_t current_sequence;
static atomic_int requested = -1;
static atomic_int active = -1;
static atomic_uint controller_input;
static atomic_uint frames;
static atomic_uint command;
static const char *TAG = "nes";

size_t nes_count(void) { return game_count; }
const char *nes_title(size_t index) { return index < game_count ? games[index].title : NULL; }
uint32_t nes_frame_count(void) { return atomic_load(&frames); }
int nes_active(void) { return atomic_load(&active); }

void nes_select(int index)
{
    atomic_store(&controller_input, 0);
    atomic_store(&requested, index);
    atomic_fetch_add(&command, 1);
}

void nes_set_input(uint32_t input) { atomic_store(&controller_input, input); }

size_t nes_copy_frame(uint8_t *out, size_t capacity, uint32_t *sequence)
{
    if (capacity < FRAME_PACKET) return 0;
    xSemaphoreTake(frame_lock, portMAX_DELAY);
    if (latest_slot < 0 || current_sequence == *sequence) {
        xSemaphoreGive(frame_lock);
        return 0;
    }
    // The video task holds one immutable slot while compressing. The NES task
    // keeps rendering into another one and can replace the pending frame.
    reading_slot = latest_slot;
    const uint8_t *pixels = frame_slots[reading_slot];
    *sequence = current_sequence;
    xSemaphoreGive(frame_lock);

    int size = LZ4_compress_fast_extState(compression, (const char *)pixels,
        (char *)out + 1, NES_PIXELS, NES_PIXELS - 1, 2);
    out[0] = size > 0;
    if (!size) {
        memcpy(out + 1, pixels, NES_PIXELS);
        size = NES_PIXELS;
    }
    xSemaphoreTake(frame_lock, portMAX_DELAY);
    reading_slot = -1;
    xSemaphoreGive(frame_lock);
    return size + 1;
}

static bool load(int index, uint8_t **rom)
{
    char path[sizeof("/library/local/.nes") + MAX_NAME];
    snprintf(path, sizeof(path), "/library/%s%s.nes", games[index].local ? "local/" : "",
             games[index].title);
    FILE *file = fopen(path, "rb");
    if (!file) return false;
    bool loaded = false;
    if (fseek(file, 0, SEEK_END) == 0) {
        long size = ftell(file);
        if (size > 0 && size <= MAX_ROM && fseek(file, 0, SEEK_SET) == 0) {
            *rom = heap_caps_malloc(size, MALLOC_CAP_SPIRAM);
            if (*rom && fread(*rom, 1, size, file) == (size_t)size)
                loaded = nes_core_load(*rom, (size_t)size);
        }
    }
    fclose(file);
    return loaded;
}

static void emulate(void *unused)
{
    (void)unused;
    bool loaded = false;
    uint8_t *rom = NULL;
    unsigned seen = 0;
    unsigned rendered = 0;
    int64_t deadline = 0;
    for (;;) {
        unsigned next = atomic_load(&command);
        if (seen != next) {
            seen = next;
            free(rom);
            rom = NULL;
            loaded = false;
            rendered = 0;
            atomic_store(&active, -1);
            xSemaphoreTake(frame_lock, portMAX_DELAY);
            latest_slot = -1;
            xSemaphoreGive(frame_lock);
            int index = atomic_load(&requested);
            if (index >= 0 && index < game_count) {
                loaded = load(index, &rom);
                if (loaded) atomic_store(&active, index);
                else ESP_LOGW(TAG, "Could not start %s", games[index].title);
            }
            deadline = esp_timer_get_time();
        }
        if (!loaded) {
            vTaskDelay(pdMS_TO_TICKS(5));
            continue;
        }
        bool publish = (rendered++ & 1) == 0;
        nes_core_frame(atomic_load_explicit(&controller_input, memory_order_relaxed),
            publish ? frame_slots[writing_slot] : NULL);
        atomic_fetch_add(&frames, 1);
        if (publish) {
            xSemaphoreTake(frame_lock, portMAX_DELAY);
            latest_slot = writing_slot;
            current_sequence++;
            for (int i = 0; i < 3; ++i) {
                if (i != latest_slot && i != reading_slot) {
                    writing_slot = i;
                    break;
                }
            }
            xSemaphoreGive(frame_lock);
        }
        deadline += nes_core_frame_period_us();
        int64_t left = deadline - esp_timer_get_time();
        if (left > 1000) vTaskDelay(pdMS_TO_TICKS(left / 1000));
        else {
            if (left < -30000) deadline = esp_timer_get_time();
            vTaskDelay(1);
        }
    }
}

static int by_title(const void *a, const void *b)
{
    return strcasecmp(((const game_t *)a)->title, ((const game_t *)b)->title);
}

static void scan_games(const char *path, bool local)
{
    DIR *dir = opendir(path);
    if (!dir) return;
    struct dirent *entry;
    while ((entry = readdir(dir)) && game_count < MAX_GAMES) {
        size_t len = strlen(entry->d_name);
        if (entry->d_type == DT_DIR || len <= 4 || len > MAX_NAME + 4 ||
            strcmp(entry->d_name + len - 4, ".nes")) continue;
        game_t *game = &games[game_count++];
        memcpy(game->title, entry->d_name, len - 4);
        game->local = local;
    }
    closedir(dir);
}

esp_err_t nes_init(void)
{
    const esp_vfs_littlefs_conf_t conf = {
        .base_path = "/library", .partition_label = "library", .read_only = true,
    };
    esp_err_t err = esp_vfs_littlefs_register(&conf);
    if (err == ESP_OK) {
        scan_games("/library", false);
        scan_games("/library/local", true);
        qsort(games, game_count, sizeof(*games), by_title);
    } else {
        ESP_LOGE(TAG, "Could not mount the library: %s", esp_err_to_name(err));
    }
    ESP_LOGI(TAG, "%u cartridges mounted", (unsigned)game_count);
    frame_lock = xSemaphoreCreateMutex();
    compression = heap_caps_malloc(sizeof(*compression), MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    if (!frame_lock || !compression) return ESP_ERR_NO_MEM;
    for (size_t i = 0; i < 3; ++i) {
        frame_slots[i] = heap_caps_malloc(NES_PIXELS, MALLOC_CAP_SPIRAM);
        if (!frame_slots[i]) return ESP_ERR_NO_MEM;
    }
    return xTaskCreatePinnedToCore(emulate, "nes", 8192, NULL, 2, NULL, 1) == pdPASS
        ? ESP_OK : ESP_ERR_NO_MEM;
}
