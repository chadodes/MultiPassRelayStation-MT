# Multipass Relay Station in Home Assistant

The station publishes its stats over MQTT (rev 0.7.0+). Home
Assistant picks everything up automatically via **MQTT discovery** —
no YAML needed for the entities themselves. This page covers the
one-time broker setup, what appears, a silence-alert automation,
and a ready-to-paste dashboard.

## 1. Broker (one-time, in Home Assistant)

If you already run the Mosquitto broker add-on + the MQTT
integration, skip to step 2.

1. **Settings → Add-ons → Add-on Store → Mosquitto broker** →
   Install, then Start. (Start on boot: on.)
2. **Settings → Devices & Services** — Home Assistant should offer
   the discovered **MQTT** integration; add it (it connects to the
   add-on automatically).
3. Create a login for the station: either a dedicated Home
   Assistant user (**Settings → People**) or a Mosquitto `logins:`
   entry in the add-on configuration. The station signs in with it.

## 2. Point the station at the broker

Flash rev 0.7.0+, open the serial console, and press **`m`**:

```
MQTT broker setup (for Home Assistant). Blank host disables MQTT.
Broker host/IP:        <- your Home Assistant IP, e.g. 192.168.0.x
Port (blank = 1883):
Username (blank = none):
Password (blank = none):
```

Settings save to NVS and the station connects on its own. Broker
details are never compiled into the firmware. Serial shows
`MQTT: connected to … — discovery + state published` on success.

## 3. What appears

One device — **Multipass Relay Station** (LilyGO T-LoRa Dual) —
with 24 entities:

- **Forwarding** (binary sensor), **Uptime**, **WiFi signal**,
  **Free heap**, **Seen table**, **TX queue**
- Per radio: **received, transmitted, bridged, new packets,
  duplicates, noise floor, channel utilisation, preset**
- **Last message** — the newest decoded channel text, with `from`
  and `side` (which channel) as attributes
- **Last position** (rev 0.7.1+) — the newest decoded GPS fix; the
  state is the sender, and `latitude` / `longitude` ride along as
  attributes, which is exactly what Home Assistant's Map card
  plots

Stats publish every 30 s to `multipass/state` (one JSON document;
each entity picks its field out of it). Decoded texts publish to
`multipass/last_message` as they arrive.

**Availability:** the station holds a Last Will on
`multipass/availability`. If it crashes, loses power, or drops off
the network, the broker itself posts `offline` and **every entity
goes unavailable within seconds** — no polling, no timeouts to tune.

## 4. Silence alert (automation)

Paste into **Settings → Automations → Create → Edit in YAML**
(or your automations.yaml). Fires if the station has been
unavailable for 5 minutes:

```yaml
alias: Multipass Relay Station silence alert
description: Station stopped reporting to MQTT
triggers:
  - trigger: state
    entity_id: sensor.multipass_relay_station_uptime
    to: unavailable
    for: "00:05:00"
conditions: []
actions:
  - action: persistent_notification.create
    data:
      title: Multipass Relay Station is silent
      message: No MQTT contact for 5+ minutes — check power and WiFi.
    # add your phone / Alexa announcement here as another action
mode: single
```

## 5. Dashboard card (Lovelace)

![The Multipass card stack running live in Home Assistant](images/ha-dashboard.png)

*The stack after ~17 h of soaking on rev 0.7.1 (2026-12-03). The
noise-floor graph earns its keep: Radio 1 (blue) holds ≈ −112 dBm
while Radio 2 (yellow) shows an interferer's bursts spiking
toward −70 dBm — still present with both antennas indoors, but
bursty rather than the solid plateau seen on the outdoor antenna.
Last decoded message, utilisation gauges, and the bridge counters
(414 packets received, 197 cross-side bridges in the first 17 h)
all read live from the MQTT entities.*

A starting layout — status strip, the two noise floors charted
(the fastest way to spot an RF interferer near either antenna),
utilisation gauges, and the last decoded message. Paste into a
dashboard view via **Edit → Raw configuration editor**, or add the
cards one by one and swap in these entity ids:

```yaml
type: vertical-stack
cards:
  - type: grid
    columns: 3
    square: false
    cards:
      - type: tile
        entity: binary_sensor.multipass_relay_station_forwarding
        name: Forwarding
      - type: tile
        entity: sensor.multipass_relay_station_uptime
        name: Uptime
      - type: tile
        entity: sensor.multipass_relay_station_wifi_signal
        name: WiFi
  - type: history-graph
    title: Noise floor (24 h)
    hours_to_show: 24
    entities:
      - entity: sensor.multipass_relay_station_radio_1_noise_floor
        name: Radio 1
      - entity: sensor.multipass_relay_station_radio_2_noise_floor
        name: Radio 2
  - type: horizontal-stack
    cards:
      - type: gauge
        entity: sensor.multipass_relay_station_radio_1_channel_utilisation
        name: Radio 1 util
        max: 100
      - type: gauge
        entity: sensor.multipass_relay_station_radio_2_channel_utilisation
        name: Radio 2 util
        max: 100
  - type: entities
    title: Last decoded message
    entities:
      - entity: sensor.multipass_relay_station_last_message
```

Entity ids follow the discovery names; if Home Assistant already
had entities with the same names it may append `_2` — check
**Settings → Devices → Multipass Relay Station** for the exact ids
in that case.

## Topics reference

| Topic | Contents | Retained |
|---|---|---|
| `multipass/state` | Full stats JSON, every 30 s | yes |
| `multipass/availability` | `online` / `offline` (Last Will) | yes |
| `multipass/last_message` | `{"text","from","side"}` per decoded text | yes |
| `multipass/last_position` | `{"latitude","longitude","from","side"}` per decoded position | yes |
| `homeassistant/…/config` | MQTT discovery, republished on connect | yes |

Publish-only: the station subscribes to nothing, so there is no
MQTT control surface. Forwarding and messaging stay on the web
dashboard / serial console.
