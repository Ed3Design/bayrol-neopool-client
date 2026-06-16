# bayrol-neopool-client

ESP-IDF HTTP client for reading pool data from a **Tasmota NeoPool Gateway**
(Bayrol Salt&Relax Pro via RS485).

## Architecture

```
ESP32 Panel  ──HTTP/1.1──►  Tasmota ESP32 @ 192.168.x.x
                              └─ NeoPool Plugin ──RS485──► Bayrol Salt&Relax Pro
```

The Tasmota device runs the [NeoPool plugin](https://tasmota.github.io/docs/NeoPool/)
and exposes pool data via its REST API (`/cm?cmnd=Status 10`).

## Files

| File | Description |
|------|-------------|
| `pool_client.h` | Public API, configuration defines, `pool_data_t` struct |
| `pool_client.c` | HTTP fetch, chunked-transfer decoder, Tasmota NeoPool JSON parser |

## Usage

```c
#include "pool_client.h"

// Once at startup
pool_client_init();

// Periodically (e.g. every 30s, from your polling task)
pool_client_poll();

// Read latest values (thread-safe copy)
pool_data_t data;
pool_client_get_data(&data);
if (data.valid) {
    printf("T=%.1f°C  pH=%.2f  ORP=%.0f mV\n",
           data.water_temp, data.ph, data.orp);
}
```

## Configuration (`pool_client.h`)

```c
#define POOL_HOST        "192.168.1.100"  // Tasmota NeoPool Gateway IP — set to yours
#define POOL_PORT        80
#define POOL_TIMEOUT_MS  4000
#define POOL_BUF_SIZE    8192
```

## Tasmota Response Format

Primary endpoint: `GET /cm?cmnd=Status%2010`

```json
{
  "StatusSNS": {
    "NeoPool": {
      "Temperature": 24.5,
      "pH":          { "Value": 7.2, "Alarm": 0 },
      "Redox":       { "Value": 710, "Alarm": 0 },
      "Hydrolysis":  { "Value": 50,  "Percent": true },
      "Pump":        { "State": 1 },
      "Filter":      { "Mode": 1 }
    }
  }
}
```

> **Note:** If `StatusSNS` contains only `Time` (no `NeoPool` key), the NeoPool
> plugin is loaded but the RS485 connection to the Bayrol controller is not working.
> Check wiring and run `NeoPool Log 4` in the Tasmota console for diagnostics.

## Implementation Notes

- **HTTP/1.1 required** — Tasmota's Arduino-based WebServer does not respond to HTTP/1.0
- **Chunked Transfer Encoding** — decoded in-place via `decode_chunked()`
- **Receive buffer in PSRAM** (`EXT_RAM_BSS_ATTR`) to avoid ESP32-P4 internal SRAM BSS collision with WiFi task stack
- **Fallback parsers** for generic pool controllers (Bayrol HTML table, flat JSON REST)
- All unavailable values are `NAN` (not `0`) — check with `isnan()` before display

## Dependencies

- ESP-IDF ≥ 5.3
- `cJSON` (bundled with ESP-IDF)
- `lwip` sockets (bundled with ESP-IDF)

## Status

- [x] HTTP/1.1 + chunked-transfer decoding
- [x] Tasmota NeoPool JSON parser (`StatusSNS.NeoPool`)
- [x] Fallback: flat JSON parser (generic pool controllers)
- [x] Fallback: HTML table parser (Bayrol PoolManager)
- [ ] NeoPool RS485 connection verified on hardware
