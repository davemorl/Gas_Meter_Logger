# Gas_Meter_Logger — Claude Instructions

## Hardware

**Board**: Adafruit ESP32-S3 Feather 8MB Flash w.FL
**Target**: `esp32s3`
**Flash**: 8 MB, QIO

### Relevant GPIO

| Label | GPIO | Use |
|-------|------|-----|
| D5    | GPIO5 | Reed contact pulse input (pull-up, FALLING edge ISR) |
| SDA   | GPIO3 | I²C data (unused in this project) |
| SCL   | GPIO4 | I²C clock (unused) |
| I2C_POWER | GPIO7 | I²C power enable (unused) |

### Gas Meter Wiring

```
BK-G40 Terminal A  ──── GPIO5 (D5)
BK-G40 Terminal B  ──── GND

Add 100 nF cap from GPIO5 to GND for hardware noise filtering.
Internal pull-up enabled in firmware; no external resistor required.
```

### Pulse Spec (Kromschroeder BK-G40)

- Type: Reed contact (dry contact, passive)
- Weight: 0.1 m³/pulse (default, configurable)
- Min pulse duration: 125 ms
- Max rate: 4 Hz
- Software debounce: 50 ms

## Build

### Prerequisites

- ESP-IDF v5.5.2 installed and sourced: `. $IDF_PATH/export.sh`
- Target configured (already in sdkconfig): `esp32s3`

### Build & Flash (first time, USB)

```bash
cd /c/GitHub/Gas_Meter_Logger
idf.py build
idf.py -p COM<N> flash monitor
```

### OTA Update (subsequent updates, no USB)

```bash
idf.py build
# Upload Gas_Meter_Logger.bin via browser:
# http://<device-ip>/update
# Or use curl:
curl -X POST http://<device-ip>/update \
     -H "Content-Type: application/octet-stream" \
     --data-binary @build/Gas_Meter_Logger.bin
```

### Partition Table

Custom `partitions.csv` (8 MB):

```
nvs       0x9000   24 KB   (NVS: WiFi creds, pulse count, MQTT config)
otadata   0xf000    8 KB   (OTA boot selector)
phy_init  0x11000   4 KB   (RF calibration)
ota_0     0x20000   3 MB   (active firmware)
ota_1     0x320000  3 MB   (OTA update target)
```

## Web Interface

| URL               | Description |
|-------------------|-------------|
| `http://<ip>/`    | Live status: volume, flow rate, MQTT, WiFi |
| `http://<ip>/mqtt` | MQTT broker URL, meter ID, interval, gas cost, pulse weight |
| `http://<ip>/update` | OTA firmware upload |

## MQTT

- **Broker**: `mqtt://192.168.44.34:1883` (default, stored in NVS)
- **Telemetry topic**: `gas/{meter_id}/telemetry` (default: `gas/gas1/telemetry`)
- **Status topic**: `gas/{meter_id}/status` → `online` / `offline` (retained, LWT)
- **Payload**: JSON — see `components/mqtt_publisher/src/mqtt_publisher.c`
- **Interval**: 60 s default

## NVS Namespaces

| Namespace | Keys |
|-----------|------|
| `gas_cfg`  | `count_hi`, `count_lo`, `today_hi`, `today_lo`, `pulse_w` |
| `mqtt_cfg` | `broker_url`, `meter_id`, `interval_s`, `gas_cost` |
| `wifi_cfg` | `ssid`, `password` (managed by wifi_manager) |

## WiFi Provisioning

On first boot (no credentials in NVS):
- SoftAP SSID: `GasMeter-XXXX` (last 2 bytes of MAC)
- Password: `gas12345`
- Connect and browse to `192.168.4.1` to enter WiFi credentials

## Monitoring Stack

- **MQTT Broker**: `192.168.44.34:1883` (Mosquitto)
- **InfluxDB**: `http://192.168.44.34:8086` (org: `oven`, bucket: `oven_telemetry`)
- **Grafana**: `http://192.168.44.34:3000`
- **Telegraf**: subscribes `gas/#` → writes `oven_telemetry` bucket
