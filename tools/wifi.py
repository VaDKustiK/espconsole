#!/usr/bin/env python3
"""Local .env/interactive USB provisioning; passwords never become CLI arguments."""
import argparse
import getpass
import json
import os
from pathlib import Path
import secrets
import re
import time

ROOT = Path(__file__).resolve().parents[1]
MAX_PROFILES = 8


def read_profiles(path):
    """Parse a deliberately small dotenv format without executing/interpolating it."""
    path = Path(path)
    path.chmod(0o600)
    values = {}
    for number, line in enumerate(path.read_text(encoding='utf-8').splitlines(), 1):
        line = line.strip()
        if not line or line.startswith('#'):
            continue
        key, separator, raw = line.partition('=')
        key = key.strip(); raw = raw.strip()
        if not separator or not re.fullmatch(r'ESP_WIFI_[1-8]_(SSID|PASSWORD)', key) or key in values:
            raise ValueError(f'{path.name}:{number}: expected a unique ESP_WIFI_1..8_SSID/PASSWORD assignment')
        try:
            if raw.startswith('"'):
                value = json.loads(raw)
                if not isinstance(value, str): raise ValueError()
            elif raw.startswith("'"):
                if len(raw) < 2 or not raw.endswith("'"): raise ValueError()
                value = raw[1:-1]
            else:
                value = raw
        except ValueError:
            raise ValueError(f'{path.name}:{number}: invalid quoting; use a JSON double-quoted or literal single-quoted value') from None
        values[key] = value
    profiles = []
    for index in range(1, MAX_PROFILES + 1):
        ssid = values.get(f'ESP_WIFI_{index}_SSID', '')
        password_key = f'ESP_WIFI_{index}_PASSWORD'
        if not ssid:
            if values.get(password_key):
                raise ValueError(f'Profile {index}: password supplied without SSID')
            continue
        if password_key not in values:
            raise ValueError(f'Profile {index}: explicitly set PASSWORD (empty only for an open network)')
        password = values[password_key]
        validate_profile(ssid, password)
        profiles.append((index - 1, ssid, password))
    if not profiles:
        raise ValueError('No networks configured; fill .env locally or use --interactive')
    return profiles


def validate_profile(ssid, password):
    if not 1 <= len(ssid.encode('utf-8')) <= 32:
        raise ValueError('SSID must be 1–32 UTF-8 bytes')
    length = len(password.encode('utf-8'))
    if length != 0 and not 8 <= length <= 63:
        raise ValueError('Password must be empty (open network) or 8–63 UTF-8 bytes')
    if '\x00' in ssid or '\x00' in password:
        raise ValueError('NUL bytes are not supported')


def open_port(port):
    import serial
    device=serial.Serial(port=None, baudrate=115200, timeout=0.2, write_timeout=2)
    device.dtr=False; device.rts=False; device.port=port; device.open()
    return device


def response(device, prefix, deadline=10, request_id=None):
    end=time.monotonic()+deadline
    while time.monotonic() < end:
        line=device.readline(4096)
        position=line.find((prefix+' ').encode())
        if position < 0:
            continue  # Normal diagnostics are never echoed by this helper.
        try:
            obj=json.loads(line[position+len(prefix)+1:])
            if request_id is None or obj.get('id')==request_id:
                return obj
        except (ValueError, AttributeError):
            continue
    raise TimeoutError('ESPConsole USB response timed out. Check that the firmware booted and close other serial monitors.')


def private_info(info, directory):
    directory.mkdir(parents=True,exist_ok=True,mode=0o700)
    directory.chmod(0o700)
    path=directory/'device.json'
    # Restrict permissions at creation, before any secret bytes are written.
    fd=os.open(path,os.O_WRONLY|os.O_CREAT|os.O_TRUNC,0o600)
    with os.fdopen(fd,'w') as out:
        if os.name == 'posix':
            os.fchmod(out.fileno(), 0o600)
        json.dump(info,out,indent=2); out.write('\n')
    return path


def main():
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--port',required=True,help='explicit native USB serial device')
    parser.add_argument('--info-only',action='store_true',help='save private local setup info, without changing Wi-Fi')
    source = parser.add_mutually_exclusive_group()
    source.add_argument('--env-file',type=Path,help='dotenv file (default: project .env when present)')
    source.add_argument('--interactive',action='store_true',help='prompt instead of reading .env')
    args=parser.parse_args()
    env_path = args.env_file or ROOT / '.env'
    profiles = None
    if not args.info_only and not args.interactive and (args.env_file or env_path.exists()):
        profiles = read_profiles(env_path)  # Validate the entire file before opening USB.
    with open_port(args.port) as device:
        device.reset_input_buffer(); device.write(b'ECINFO\n')
        info=response(device,'ECINFO',deadline=15)
        if not isinstance(info.get('token'),str) or len(info['token']) != 32:
            raise ValueError('Invalid setup response')
        destination=private_info(info,ROOT/'secrets')
        print(f'Local admin/hotspot details saved privately in {destination}. Do not share that file.')
        if args.info_only:
            return
        if profiles is None:
            profiles = []
            print('Enter up to eight 2.4 GHz networks. Password input is hidden.')
            for slot in range(MAX_PROFILES):
                ssid=input(f'Profile {slot+1} SSID (empty to finish): ')
                if not ssid: break
                password=getpass.getpass('Wi-Fi password (empty only for open network): ')
                validate_profile(ssid,password)
                profiles.append((slot, ssid, password))
        capacity = info.get('max_profiles', 4)
        if any(slot >= capacity for slot, _, _ in profiles):
            raise ValueError('Device firmware has fewer profile slots; install the current ESPConsole build first')
        for slot, ssid, password in profiles:
            request_id=secrets.token_hex(4)
            data={'id':request_id,'token':info['token'],'slot':slot,'ssid':ssid,'password':password}
            encoded=b'ECSET '+json.dumps(data,ensure_ascii=False,separators=(',',':')).encode('utf-8')+b'\n'
            if len(encoded) > 500:
                raise ValueError('Escaped credential data exceeds the USB command limit')
            device.write(encoded)
            result=response(device,'ECRESULT',request_id=request_id)
            del data,password
            if not result.get('ok'):
                raise RuntimeError(result.get('error','Profile save failed'))
            print(f'Profile {slot+1} saved to the ESP32.')
        profiles.clear()
        for _ in range(15):
            time.sleep(2)
            device.write(b'ECINFO\n'); info=response(device,'ECINFO')
            if info['ip'] != '192.168.4.1': break
        private_info(info,destination.parent)
        print(f"Current device URL: http://{info['ip']}:8080 (it may still be connecting). Also try http://espconsole.local:8080.")


if __name__=='__main__':
    main()
