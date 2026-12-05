#!/usr/bin/env python3
"""Multipass Relay Station - one-shot serial setup.

After a factory flash wipes NVS, run this instead of typing the
WiFi and MQTT prompts by hand:

    py multipass_setup.py

It reads multipass_setup.json (same folder as this script) and
walks the station's 'w' (WiFi) and 'm' (MQTT) serial prompts for
you. Close miniterm/PuTTY first - only one program can hold the
COM port at a time. Opening the port does not reboot the station
(the 4-pin header has no reset line), so it can be running
normally when you do this. Requires pyserial (you already have
it - miniterm uses it).
"""
import json
import os
import sys
import time

import serial

HERE = os.path.dirname(os.path.abspath(__file__))
with open(os.path.join(HERE, "multipass_setup.json")) as f:
    cfg = json.load(f)

PORT = cfg.get("port", "COM4")
ser = serial.Serial(PORT, 115200, timeout=0.25)
time.sleep(0.5)
ser.reset_input_buffer()


def wait_for(token, timeout=20):
    data = b""
    deadline = time.time() + timeout
    while time.time() < deadline:
        chunk = ser.read(512)
        if chunk:
            data += chunk
            sys.stdout.write(chunk.decode("utf-8", "replace"))
            sys.stdout.flush()
            if token.encode() in data:
                print()
                return
    raise SystemExit(
        f'\nTimed out waiting for "{token}". Is the station idle at '
        "its serial console? (If a prompt was left open, power-cycle "
        "the station and retry.)"
    )


def send_line(text):
    ser.write(text.encode() + b"\r")
    time.sleep(0.2)


print(f"--- WiFi setup on {PORT} ---")
ser.write(b"w")
wait_for("SSID: ")
send_line(cfg["wifi_ssid"])
wait_for("Password: ")
send_line(cfg["wifi_password"])
wait_for("Saved. Connecting to")

print("--- MQTT setup ---")
time.sleep(0.5)
ser.write(b"m")
wait_for("Broker host/IP: ")
send_line(cfg["mqtt_host"])
wait_for("Port (blank = 1883): ")
send_line(str(cfg.get("mqtt_port", "")))
wait_for("Username (blank = none): ")
send_line(cfg.get("mqtt_user", ""))
wait_for("Password (blank = none): ")
send_line(cfg.get("mqtt_password", ""))
wait_for("MQTT settings saved")

print("\nDone - WiFi and MQTT are set. The station connects on its own.")
ser.close()
