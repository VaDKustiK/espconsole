idf_component_register(
    SRCS "main.c" "wifi.c" "usb.c" "nes.c" "server.c" "lz4/lz4.c"
         "nes_core.cpp" "infones/InfoNES.cpp" "infones/InfoNES_Mapper.cpp" "infones/K6502.cpp"
    INCLUDE_DIRS "."
    REQUIRES esp_wifi esp_event esp_netif nvs_flash esp_http_server esp_timer json
    EMBED_FILES "../web/index.html" "../web/style.css" "../web/app.js")
set_source_files_properties("infones/InfoNES.cpp" "infones/InfoNES_Mapper.cpp" "infones/K6502.cpp"
    PROPERTIES COMPILE_OPTIONS "-Wno-write-strings;-Wno-register")
