# Pocket Homelab Monitor

Portable homelab monitoring keychain based on an ESP32-C3 SuperMini, with 4 MB
flash and no PSRAM. The current V0.7 firmware uses ESPHome with ESP-IDF and
reports service health, Wi-Fi, Tailscale and heap memory over native USB serial.
Only the board and a USB data
cable are needed for this phase.

The eventual keychain will display these service health results on an I²C OLED.

## Current scope

- Two saved Wi-Fi networks, with DHCP and ESPHome's automatic reconnection.
- Connection and disconnection messages, plus connected SSID and IPv4 address.
- Connectivity status at boot, on connection changes, and every 10 seconds.
- Native USB Serial/JTAG logging configured at 115200 baud and DEBUG level.
- Pinned minimal Tailscale component, hostname `pocket-monitor`, four peer slots,
  certificate verification enabled, and anonymous telemetry disabled.
- Tailscale connection status, assigned VPN IP, free internal byte-addressable
  heap, and largest free block at startup and every 10 seconds.
- Dynamic Uptime Kuma monitor discovery, cached metadata, and a sequential
  heartbeat refresh every 10 seconds once both Wi-Fi and VPN are ready.
- Individual service states and an aggregate summary, with independent freshness
  and fault reasons. Failed or partial polls retain the last complete snapshot,
  its timestamps and its growing age; stale statuses are labeled `last_known`.

OLED, battery sensing, buttons, and sleep modes are deferred.
There is no Home Assistant API, MQTT, web server, fallback hotspot, or OTA service.

## Project layout

```text
pocket-monitor.yaml         Device, ESP32 hardware, logger, package includes
packages/
  wifi.yaml                 Saved networks and connection event handlers
  diagnostics.yaml          Shared status logging and 10-second timer
  tailscale.yaml            Pinned minimal VPN package and serial heap diagnostics
  uptime-kuma.yaml          Kuma polling setup and main-loop coordination
includes/
  kuma_client.h             Background HTTP task, cache publication, serial output
  kuma_timing.h             5-second connection wait and request/read budgets
  kuma_vpn_diagnostics.h    Read-only peer, session and outbound-route snapshots
  kuma_parser.h             Bounded metadata / one-heartbeat-at-a-time JSON parsing
  kuma_freshness.h          Complete-snapshot publication, fault state, timestamps
  kuma_reader.h             Bounded, deadline-aware HTTP body reader
tests/                      Host parser / reader / freshness tests and fixtures
secrets.example.yaml        Placeholder credentials; safe to track
secrets.yaml                Local credentials; ignored by Git
requirements-dev.txt        ESPHome version used for development
.venv/                      Existing local Python environment; ignored
.esphome/                   Generated sources and build output; ignored
```

Secrets referenced inside packages resolve to the root `secrets.yaml`. Future
features can be added as packages without mixing them into the hardware setup.

## Development setup on macOS

Run commands from this directory in the VS Code terminal. The existing `.venv`
already contains **ESPHome 2026.12.2**; no installation or upgrade is needed.

```sh
source .venv/bin/activate
esphome version
```

On a fresh checkout only, create a Python virtual environment and install the
pinned development dependency:

```sh
python3 -m venv .venv
.venv/bin/python -m pip install -r requirements-dev.txt
```

ESPHome's build tooling may download its required ESP-IDF SDK and compiler on the
first full compilation. V0.4 also fetches the pinned Tailscale source and its
required cJSON dependency from the ESP component registry.
V0.5-V0.6 uses ESPHome's built-in `json:` component to select ArduinoJson **7.4.3**;
no additional Python packages, Home Assistant services, or server software are
installed. The existing Tailscale HTTP-client dependency supplies ESP-IDF HTTP.

In a workspace-restricted shell, ESPHome's normal macOS cache may be unwritable.
Use its supported cache override to keep SDK files inside the ignored project
directory (this was used for the initial source-generation check):

```sh
export ESPHOME_ESP_IDF_PREFIX="$PWD/.esphome/idf"
```

An unrestricted terminal can use the normal shared cache by leaving this unset.
Keep the chosen cache location consistent between builds. If switching cache
locations causes a CMake source-path mismatch, run
`.venv/bin/esphome clean pocket-monitor.yaml` before compiling again. This removes
generated files on the Mac; it does not connect to or erase the ESP32.

### Local credentials

A local `secrets.yaml` is initially populated with the example placeholders. If
it does not exist on a fresh checkout, create it without overwriting an existing
file:

```sh
cp -n secrets.example.yaml secrets.yaml
chmod 600 secrets.yaml
```

Open `secrets.yaml` in VS Code and replace all four placeholders with credentials
for two distinct **2.4 GHz** networks. The ESP32-C3 does not support 5 GHz Wi-Fi.
Keep values quoted; YAML single quotes are useful for passwords containing
backslashes or `#` (write a literal single quote as two single quotes).

For V0.4 also supply `tailscale_auth_key` locally: a one-time, non-ephemeral key
created with `tag:pocket-monitor`. The current local key is already populated.
The tag is assigned by the auth key/control plane, not by a YAML `tags` option.
The existing, user-verified policy permits this tag to reach `100.99.8.68` on TCP
port 3001 only. This project does not change the tailnet access policy.

Keep credentials local. Never paste them into chat or commit `secrets.yaml`.
Check the ignore rule with:

```sh
git check-ignore -v secrets.yaml
```

Firmware binaries and generated C++ contain the configured credentials, so build
artifacts are ignored too. Never share firmware images containing the auth key.
Serial logs intentionally contain SSIDs, IP addresses and service display names, but do not print auth
keys or passwords. Upstream auth-key-prefix messages are suppressed.

### Validation and compilation

```sh
.venv/bin/esphome config pocket-monitor.yaml
```

This validates YAML, packages, and component options. By default ESPHome redacts
`!secret` values from the configuration output; do not add `--show-secrets`.
Placeholder credentials allow schema validation but cannot establish connections.

After replacing the credentials locally, tell the development collaborator that
they are ready. The next step is validation followed by **compilation only**:

```sh
.venv/bin/esphome compile pocket-monitor.yaml
```

Compilation does not upload or prove that the device boots. A successful schema
check also does not compile the C++ logging lambda. The full build must verify
that before upload.

Run the exact firmware parser and HTTP reader on the Mac with AddressSanitizer
and UndefinedBehaviorSanitizer, after compilation has fetched the pinned headers:

```sh
.venv/bin/python tests/run-tests.py
```

The runner uses the existing macOS `clang++`; it installs nothing. Captured API
responses under `.esphome/kuma-samples/` are tested locally when present, without
printing service names. Captures, test binaries, and firmware artifacts are
ignored by Git.

### USB upload and logging — after explicit upload approval

Do not upload until the firmware has compiled and you approve hardware flashing.
Avoid `esphome run` during preparation: it compiles **and uploads**.

List the macOS USB serial ports without opening the device:

```sh
.venv/bin/python -m serial.tools.list_ports
```

After approval, replace the example port below with the actual `/dev/cu.usbmodem…`
port. Close other serial monitors before uploading or opening logs.

**Preserve NVS when uploading.** Source review of the installed ESPHome 2026.12.2
shows that its native ESP-IDF USB upload writes the merged `firmware.factory.bin`
at address zero. The padded image spans the NVS partition, so do not use
`esphome upload`, `esphome run`, a browser factory flasher, or the merged factory
image for this device's identity-preserving updates.

The V0.5-V0.6 partition table is byte-for-byte identical to the archived working
V0.4 table. For an approved update of this existing device, use only the app image
at the app offset from `build/flasher_args.json` (**0x10000** in this build),
leaving bootloader, partition table, OTA selection data, and NVS untouched. The
example below is documentation only; **no upload has been performed**:

```sh
.venv/bin/python -m esptool --chip esp32c3 --port /dev/cu.usbmodemEXAMPLE --baud 460800 write-flash 0x10000 .esphome/artifacts/v0.7/pocket-monitor.bin
.venv/bin/esphome logs pocket-monitor.yaml --device /dev/cu.usbmodemEXAMPLE
```

Before executing this later, confirm the device still uses the matching partition
layout and boots the app at that offset. Never use `erase-flash` or erase NVS.

The logger and serial monitor use 115200 baud. The transport is the C3's native
USB Serial/JTAG controller, so this is a host serial setting rather than a
physical UART bit rate. If using another monitor, select 115200, 8 data bits, no
parity, 1 stop bit, and no flow control.

The port can change after a reset or first upload. If automatic download mode
fails, hold the onboard BOOT button, press and release RESET, then release BOOT
and list ports again. These are the board's built-in programming controls; no
external button firmware is configured.

## Configuration decisions

- `esp32-c3-devkitm-1` is a compatible ESP32-C3 build profile for the SuperMini.
  The variant is also explicit and flash size is fixed at `4MB`. No board pin
  aliases, onboard LED, peripheral pins, or PSRAM component are used. This
  profile has booted successfully in V0.3 according to the user's tests;
  V0.4 networking is also user verified; V0.5-V0.6 still needs hardware testing.
- `framework.type: esp-idf` uses the installed ESPHome release's recommended
  ESP-IDF version (**6.1.1** with ESPHome 2026.12.2) and native ESP-IDF build
  toolchain. No Arduino dependencies or manual
  USB SDK flags are needed. ESPHome configures the USB console from the logger.
- `hardware_uart: USB_SERIAL_JTAG` explicitly selects native USB instead of
  GPIO UART0. DEBUG logging helps initial bring-up; project messages use INFO
  and WARN under the `pocket.boot` and `pocket.wifi` tags.
- Wi-Fi `output_power: 8.5dB` is the user's verified stability setting. V0.4
  preserves the entire working Wi-Fi package unchanged.
- `fast_connect: false` allows scanning across saved networks. Both have equal
  priority; the order in the file is not a strict primary/backup guarantee.
  Network failover and reconnection are handled by ESPHome, with no blocking
  connection loop in project code. This does not promise seamless roaming.
- `reboot_timeout: 0s` disables Wi-Fi outage reboots so offline status remains
  observable. Connection retries remain enabled. If the underlying Wi-Fi stack
  stalls, a manual reset may be necessary; revisit this policy after testing.
- `power_save_mode: none` provides an initial connectivity baseline. This phase
  does not attempt battery optimization.
- SSID and IP formatting uses the buffer APIs present in ESPHome 2026.12.2.
  `min_version` rejects older releases; `requirements-dev.txt` records the exact
  release used. Revalidate and compile before changing ESPHome versions.

See the official [ESP32](https://esphome.io/components/esp32/),
[logger](https://esphome.io/components/logger/),
[Wi-Fi](https://esphome.io/components/wifi/), and
[CLI](https://esphome.io/guides/cli/) documentation.

## Tailscale integration and identity

The reviewed release is [v0.5.51](https://github.com/Csontikka/esphome-tailscale/releases/tag/v0.5.51),
pinned to **`aad4320f677dfa2a45ccd56d2dbc627897cc0d81`**. ESP-IDF 6.1 support
arrived in v0.5.42; this pin includes subsequent no-PSRAM C3 restart fixes.
It compiles with ESPHome 2026.12.2 and ESP-IDF 6.1.1 without an SDK downgrade.
No-PSRAM operation remains experimental.

`packages/tailscale.yaml` imports the upstream
[`tailscale-core.yaml`](https://github.com/Csontikka/esphome-tailscale/blob/aad4320f677dfa2a45ccd56d2dbc627897cc0d81/packages/tailscale/tailscale-core.yaml)
for its SNTP clock and lwIP settings. Its nested external source is overridden
with a **single mapping**, replacing the upstream list instead of appending to
it, because that list hardcodes `ref: main`. Validation confirmed exactly one
external source at the pinned SHA. The main logger overrides the upstream baud
rate and keeps native USB at 115200. No Home Assistant API or diagnostic
entities are registered.

The compiled peer ceiling and runtime limit are both four. `derp_tls_verify:
true` keeps relay certificate validation enabled, the public CA bundle is
present, and `CONFIG_ESP_TLS_INSECURE` is disabled. The core package supplies
SNTP; DNS, NTP and Internet access to Tailscale services are needed independently
of the port-3001 tailnet policy. Telemetry and the optional library HTTP server
(`CONFIG_ML_ENABLE_CONFIG_HTTPD`) are disabled.

The upstream wrapper logs an auth-key prefix at INFO, so its `tailscale` tag is
restricted to WARN. `ml_coord` is silenced in ESPHome and in the native logger
after component setup because its error path can print server response text.
No debug switch or runtime auth-key editor is exposed. Project status logs
contain only connectivity, IP and heap values. Some detailed control-plane
error messages are consequently unavailable.

The reviewed `microlink.c` loads and commits the machine, WireGuard and discovery
identity keys in the `microlink` NVS namespace. Ordinary reboots reuse them; no
project reset/erase action is configured. NVS open/save failures can still cause
a temporary identity, so persistence must be checked on hardware. After
registration, reconnects use that saved identity. A consumed one-time auth key
cannot register a replacement identity after NVS loss or required node-key
replacement. Check the node's expiry state in the admin console; the firmware
does not change expiry or access policies.

Four peer slots do not bound all dynamic allocations. TLS handshakes, tailnet
map size and heap fragmentation still matter. Diagnostics report **internal,
8-bit-capable heap in bytes**; a large total free heap does not guarantee a
large enough contiguous block. Upstream recovery can restart the VPN or reboot
the device even with Wi-Fi outage reboots disabled. `CONNECTED` does not verify
TCP access to Kuma; V0.5-V0.6 performs that HTTP work separately.

The no-PSRAM client uses one DERP connection. Device-initiated traffic can fail
when a peer is reachable only through another relay region. Verify the intended
path during service-polling hardware acceptance. The upstream v0.5.52 changelog describes a cross-region fix for
PSRAM boards while retaining one relay for no-PSRAM boards. No relay region is
changed here.

## Uptime Kuma polling

Configure the endpoint through the root YAML substitutions:

```yaml
substitutions:
  kuma_base_url: "http://100.99.8.68:3001"
  kuma_status_page: "pocket-monitor"
```

The module requests `/api/status-page/<slug>` for `publicGroupList` monitor IDs
and names, then `/api/status-page/heartbeat/<slug>` for the newest heartbeat by
UTC timestamp. Metadata is cached for 15 minutes; it is not fetched on every
10-second heartbeat refresh. A good metadata response is retained even if the
first heartbeat request fails. A catalog refresh preserves previous states by
ID; new monitors start UNKNOWN. No monitor IDs or display names are hardcoded.

The MacBook measurement before implementation was:

| Response | HTTP | Decoded bytes | Mac latency | Contents |
| --- | ---: | ---: | ---: | --- |
| Metadata | 200 | 731 | 82 ms | 1 group, 4 monitors; longest name 23 bytes |
| Heartbeats | 200 | 24,354 | 149 ms | 4 monitor IDs, 400 heartbeat records |

These are Mac measurements, not ESP32 timings. A full heartbeat-history JSON tree
is unnecessary: the firmware reads 512-byte chunks, parses one filtered heartbeat
at a time, and retains only the newest status/time for each known monitor. The
JSON allocator has an 8,192-byte request-allocation ceiling, plus small allocator
bookkeeping. Host tests measured a 4,548-byte peak on the captured data; the
ESP32 reports its own `json_peak`, free heap and largest block for each request.
It never mutates Tailscale's cJSON allocator.

| Bound | Value |
| --- | ---: |
| Cached monitors | 16 |
| UTF-8 display name | 96 bytes, rejected rather than truncated if longer |
| Metadata transfer | 8,192 decoded body bytes |
| Heartbeat transfer | 131,072 decoded body bytes; not allocated as one buffer |
| Body buffer / SDK RX / SDK TX | 512 / 512 / 512 bytes |
| JSON nesting | 12 |
| Persistent HTTP worker stack | 8,192 bytes, allocated when connectivity is ready |
| TCP connection wait | 5 seconds |
| Header/body socket wait / elapsed request budget | 750 ms / 12 seconds |

Requests run one at a time on a priority-1 FreeRTOS task. The main loop only
checks connectivity and publishes completed results every 200 ms. An in-flight
job prevents another poll from starting. Parsing yields after every 32 retained
heartbeat objects; network/Tailscale tasks continue independently. Elapsed-time
checks occur between body reads; an SDK blocking call can finish after that
deadline. Reconnection triggers a new poll, and responses from an earlier
connectivity generation are discarded.

The client requires HTTP 200 and uncompressed `application/json`. It disables
redirects and sends no administrative credentials. Content-Length limits,
JSON completion, trailing data and HTTP transfer completion are all checked.
Chunked transfers must terminate completely too. A valid JSON prefix inside an
incomplete/oversized HTTP body is rejected. New statuses are staged separately
and published only after all checks pass. An optional HTTPS base URL uses the
public CA bundle; Tailscale TLS verification is unchanged.

Status codes follow [Kuma's definitions](https://github.com/louislam/uptime-kuma/blob/master/src/util.ts):
`0=DOWN`, `1=UP`, `2=PENDING`, `3=MAINTENANCE`. Missing monitor entries, empty
heartbeat arrays, missing/non-integer statuses and unfamiliar codes become
UNKNOWN. Malformed JSON, missing/duplicate metadata IDs, invalid UTC timestamps,
HTTP errors, connectivity loss, and bound violations retain the last snapshot
and mark it STALE. They never turn all services DOWN. SQL UTC timestamps and
equivalent ISO `T`/`Z` timestamps with up to nine fractional digits are accepted.

The aggregate is DEGRADED when any cached service is DOWN, otherwise PENDING,
UNKNOWN, MAINTENANCE or ALL_UP in that order. Acquisition freshness is independent
of this aggregate. Kuma itself may cache heartbeat
responses for a minute (and metadata for five minutes); ten-second polling does
not force a new server-side probe. The firmware preserves heartbeat timestamps
and does not equate an unchanged server response with a new service observation.
See the upstream [status-page routes](https://github.com/louislam/uptime-kuma/blob/master/server/routers/status-page-router.js).

Serial request reports include HTTP status, received body bytes, end-to-end
latency, JSON allocation peak, and free/largest internal heap before and after
HTTP-client cleanup. Individual states and the aggregate are printed after each
poll; while offline the cached stale summary is repeated every 10 seconds.

## V0.7 freshness and fault handling

The published snapshot changes only after a **complete successful polling cycle**:
required metadata (at startup or the 15-minute refresh) and heartbeat HTTP/JSON
validation must both succeed. Between catalog refreshes, cached metadata plus a
successful heartbeat request is a complete cycle. A successful metadata request
followed by a failed heartbeat updates only a private ID/name catalog. It cannot
change the published monitor list, display names, health, heartbeat timestamps,
aggregate or last-success timestamps. The next poll can reuse that catalog.

Freshness is separate from each monitor's `UP`, `DOWN`, `PENDING`, `MAINTENANCE`
or `UNKNOWN` health:

| Freshness state | Meaning |
| --- | --- |
| `LIVE` | The latest complete polling cycle succeeded. |
| `UNKNOWN` | No complete cycle since startup/link recovery, or a local worker/client allocation fault. |
| `WIFI_DISCONNECTED` | Wi-Fi is unavailable; takes precedence if VPN is also unavailable. |
| `VPN_DISCONNECTED` | Wi-Fi is ready but Tailscale is unavailable. |
| `KUMA_UNREACHABLE` | Connection/read/deadline failure, broken transport, or HTTP 5xx. |
| `INVALID_RESPONSE` | Unexpected HTTP status (including redirects/4xx), content type/encoding, oversized body, invalid JSON/schema, or unconfirmed transfer completion. |

A previously published snapshot is `STALE` in every state except `LIVE`.
Before the first complete success, output says `snapshot=NONE`, service health
`UNKNOWN`, and age `unavailable`; partially discovered services are not shown.
Connectivity loss invalidates freshness on the next main-loop tick (nominally
within 200 ms), without waiting for a request timeout or ten-second poll. A failed
cycle invalidates it when the worker's completion is processed. Old responses
from an earlier connectivity generation are discarded even after reconnection.
Restored links leave freshness `UNKNOWN` until a new complete cycle succeeds.
An outage never assigns `DOWN` to services. Valid empty/missing heartbeat lists
can produce **LIVE acquisition with UNKNOWN service health**.

Each complete cycle records its completion time using 64-bit monotonic uptime
and, when the existing SNTP clock is synchronized, UTC epoch seconds. Serial
output reports `last_success_uptime_ms`, `last_success_utc_epoch_s` (or
`unsynchronized`) and `last_success_age_ms`. Failed cycles never update those
timestamps. Age uses monotonic time, so clock corrections and the 32-bit
millisecond rollover do not affect it. These data live in RAM; reboot starts
with no service snapshot and does not write freshness data to NVS.

Serial lines use `verified=UP` only for LIVE acquisition, and `last_known=UP |
STALE` otherwise. Aggregate output is labeled `VERIFIED` or `LAST_KNOWN_STALE`.
The fault reason and age are repeated every ten seconds, including while offline.
`LIVE` describes acquisition from Kuma, not the recency of Kuma's own probe:
the original per-monitor heartbeat timestamps remain available separately.

For a future OLED, read `pocket_monitor::kuma().cache()` and
`pocket_monitor::kuma().freshness()` **on the ESPHome main loop**. The latter
exposes `state()`, `has_snapshot()`, `live()`, `stale()`,
`last_success_uptime_ms()`, `last_success_utc_epoch_s()` (zero if unsynchronized)
and `age_ms(now_uptime_ms)`. Check `has_snapshot()` before displaying age.
The worker only modifies staging data; the main loop publishes it atomically.
The parser, HTTP reader, timeouts, response bounds, 8 KiB task stack, asynchronous
execution and single-job busy gate are preserved. A bounded separate catalog
adds approximately 1.7 KiB of static storage; no response history or dynamically
allocated freshness objects are retained. Existing per-request and ten-second
heap/largest-block diagnostics continue.

Illustrative serial sequence (not captured from this build on hardware):

```text
Freshness: UNKNOWN -> LIVE | snapshot=LIVE
Freshness=LIVE | snapshot=LIVE | last_success_age_ms=24 last_success_uptime_ms=12000 last_success_utc_epoch_s=1798232400
Example service [id=101]: verified=UP | heartbeat=2026-12-25 20:59:59 | LIVE
Freshness: LIVE -> KUMA_UNREACHABLE | snapshot=STALE
Polling cycle failed; last complete snapshot and timestamps preserved.
Freshness=KUMA_UNREACHABLE | snapshot=STALE | last_success_age_ms=15000 last_success_uptime_ms=12000 last_success_utc_epoch_s=1798232400
Example service [id=101]: last_known=UP | heartbeat=2026-12-25 20:59:59 | STALE
Summary [LAST_KNOWN_STALE]: ALL_UP | total=1 UP=1 DOWN=0 PENDING=0 MAINTENANCE=0 UNKNOWN=0 | freshness=KUMA_UNREACHABLE
Freshness: KUMA_UNREACHABLE -> LIVE | snapshot=LIVE
```

## Diagnosing Kuma connection timeouts

The reported `HTTP=0 bytes=0` failures at 750–800 ms match the former
`esp_http_client_config_t.timeout_ms = 750`. SDK error **32774 / 0x8006** is
`ESP_ERR_ESP_TLS_CONNECTION_TIMEOUT`. ESP-IDF uses its esp-tls transport layer for
plain TCP too: for this `http://` URL the message does not establish a TLS
certificate problem. Failure occurs before HTTP headers or JSON parsing. The
reported roughly 72 KB free heap / 51 KB largest block is not evidence of allocation
failure, although runtime memory must still be observed.

The first diagnostic change gives **connection establishment 5 seconds**. After
`esp_http_client_open` succeeds, headers/body return to the existing **750 ms**
socket timeout. The elapsed request budget is now **12 seconds**, rather than
the previous four seconds, so a connection established near five seconds is not
immediately rejected. A regression test covers this case. Requests still run on
the existing background worker; its busy gate prevents overlapping polls even
when a request runs longer than the nominal ten-second polling interval. JSON
parsing and response limits remain unchanged. V0.7 strengthens complete-snapshot
publication and makes freshness/fault reasons explicit.

Each request reports `phase`, `connect_ms`, HTTP code, bytes and full latency.
Failures also report SDK error name/code, socket errno, transport error,
mbedTLS error and certificate flags; keys and response bodies are never printed.

Before and after each polling job, `pocket.kuma.vpn` queues a non-blocking
`tcpip_try_callback` snapshot. This reports:

- The lwIP interface and source IPv4 address selected for `100.99.8.68`.
- Active peer occupancy, completed netmap count, map-stale flag and home DERP region.
- Peer IPs, their netmap online flags, selected DIRECT/DERP output, WireGuard
  session state and peer home DERP regions. Parked peers are listed separately.
- Whether the Kuma node is in the active table, parked, or absent.

The pinned upstream wrapper exposes only a peer count, so the helper uses the
live WireGuard netif's registered DERP callback context to obtain its microlink
owner and call the public peer/diagnostic APIs. This matches commit
`aad4320f677dfa2a45ccd56d2dbc627897cc0d81`; vendor source is not patched. All
access stays on the TCP/IP thread, the handle is not retained, and compile-time
assertions check peer/range layouts. These are best-effort snapshots, as the
upstream peer-info API is itself unlocked. The helper creates no new task,
entity, socket, route or NVS entry. A stalled diagnostic callback produces a
warning instead of blocking the main loop. Numeric IPv4 base URLs are supported
for these peer diagnostics; the supplied Kuma URL qualifies. Re-review the
callback context/layout assumptions before changing the upstream pin.

Source review of the pinned outbound path found:

- The VPN netif covers `100.64.0.0/10`. TCP output selects a WireGuard peer by
  longest matching AllowedIPs prefix. A connected control plane alone does not
  guarantee the target is in that table or has an established session.
- Without a usable session, outgoing traffic requests a handshake; initial
  setup/retry timing can exceed 750 ms. `selected=DIRECT` means a UDP endpoint is
  currently selected, not that the HTTP connection has succeeded.
- An absent UDP endpoint selects DERP. This pin sends through its single home
  relay connection; differing device/peer home regions can prevent outbound
  traffic. A longer timeout cannot fix such a route limitation by itself.
- `max_peers: 4` sets both runtime and compiled peer capacity. A full table can
  park additional peers. Offline/unconfirmed slots may be evicted for online
  peers, while already-confirmed online peers can keep the table occupied.

**The peer limit remains four.** If approved hardware testing shows a fresh
netmap with the Kuma peer missing/parked and all four active slots occupied,
capture those logs and propose a reviewed increase (for example to eight) before
changing it. Absence with free slots is not evidence that increasing the limit
will help. Subsequent user diagnostics confirmed that the Kuma peer is present,
online and within the limit, but device home DERP 4 differed from peer DERP 21
with `session=NOT_UP`. The existing controlled diagnostic therefore pins
`derp_region: 21` and `netcheck_override: false`. V0.7 preserves these settings,
the source pin, identity, credentials, TLS verification and access policy.

Illustrative output, not a captured result from this build:

```text
[I][pocket.kuma]: HTTP timing: connect_timeout_ms=5000 io_timeout_ms=750 request_deadline_ms=12000; one polling job at a time.
[I][pocket.kuma.vpn]: before poll: dst=100.99.8.68 route=wg1 source=100.107.114.113 wg=YES active=3/4 netmaps=1 map_stale=NO home_derp=4
[I][pocket.kuma.vpn]: Kuma peer: present=YES parked=NO online=YES wg_peer=YES session=NOT_UP selected=DERP peer_derp=4
[I][pocket.kuma]: metadata: FAILED | phase=connect connect_ms=5001 HTTP=0 bytes=0 latency_ms=5003 ...
[W][pocket.kuma]: metadata error: HTTP connection failed or timed out | sdk=... socket_errno=... transport=ESP_ERR_ESP_TLS_CONNECTION_TIMEOUT(0x8006) ...
```

If the longer wait works, expect `phase=complete`, HTTP 200 and service summaries.
If failures simply move to about five seconds, inspect the before/after peer,
session, interface and DERP-region evidence before choosing the next change.

## Hardware acceptance checks

After a successful build and an approved upload:

1. Open USB logs and reset the device. Confirm boot output and either the
   connected status or repeated disconnected status.
2. Confirm a connection message shows the expected SSID and a DHCP-assigned IP.
3. Confirm a `pocket.wifi` status line appears approximately every 10 seconds.
4. Make the connected access point unavailable. Confirm a disconnection event,
   continued status output, and automatic connection to the other saved network
   when it is reachable. Record how long recovery takes.
5. Test each saved network independently. With both unavailable, confirm offline
   messages continue; restore one and confirm reconnection without a reset.
6. Power-cycle with each network available separately and repeat the boot check.

For V0.4, after approval of an app-only upload:

1. Watch `pocket.tailscale` change to `CONNECTED` with a `100.x` address. Record
   free heap and the largest block during startup and after connection.
2. In the Tailscale admin console, confirm hostname `pocket-monitor`, tag
   `tag:pocket-monitor`, the expected expiry state, and one registered device.
3. Reboot and power-cycle several times. Confirm the same node and Tailscale IP
   return without another auth key or duplicate registrations.
4. Exercise Wi-Fi loss, recovery, and both saved networks; watch for heap
   degradation, registration failures, and repeated recovery reboots.
5. Leave it connected and monitor heap stability before and during Kuma polling.

For V0.5-V0.6, after app-only upload approval:

1. Confirm the first connected cycle fetches metadata once, then heartbeats.
   Compare all dynamically discovered names and statuses with the Kuma status
   page. Confirm all five status labels and summary counts as the relevant
   service states become available.
2. Confirm heartbeat requests occur approximately every 10 seconds and metadata
   requests only at startup and the 15-minute catalog refresh. Confirm sequential
   request reports, no overlapping jobs, and continued Wi-Fi/VPN serial output.
3. Record per-request free heap, largest block and JSON peak, and allow a long
   run through at least one metadata refresh. Check that heap does not steadily
   decrease or trigger Tailscale recovery reboots.
4. Disconnect Wi-Fi, restore it, and test another saved network. Verify cached
   results become STALE without changing all service states to DOWN, then
   recover to LIVE after a complete successful fetch.
5. Make Kuma temporarily unavailable or use an invalid slug in an approved test
   build. Verify explicit HTTP/connection errors and preservation of old states.
   Parser fixtures cover malformed bodies, missing IDs, empty histories and
   truncated HTTP; do not install a fault-injection server without approval.
6. Reboot and confirm the existing Tailscale node/IP returns, then polling starts
   again. No NVS reset, policy change, OLED, buttons, battery or sleep logic is
   part of these acceptance checks.

For V0.7, after separate app-only upload approval:

1. Before the first successful cycle, verify `snapshot=NONE`, no invented service
   states and age `unavailable`. A complete cycle must publish all service data
   together and transition to `LIVE` with both time fields (UTC may be unsynchronized).
2. After a successful cycle, disconnect Wi-Fi. Verify `WIFI_DISCONNECTED` and
   `STALE` within the next main-loop tick, preserved `last_known` states/counts/
   heartbeat timestamps, unchanged success timestamps and growing age. Restore
   connectivity; require a new complete poll before `LIVE` returns.
3. Exercise VPN loss without changing identity, policies or NVS. Verify
   `VPN_DISCONNECTED` while Wi-Fi remains ready. If both links fail, verify
   Wi-Fi takes precedence. Reconnection must not publish an older in-flight result.
4. Make Kuma temporarily unavailable in an approved test window. Expect
   `KUMA_UNREACHABLE`, explicit HTTP/transport diagnostics, `LAST_KNOWN_STALE`
   summaries and no synthetic all-DOWN condition. Restore it and verify automatic
   LIVE recovery and a new success timestamp.
5. Use host fixtures for malformed/oversized JSON, failed metadata or heartbeats,
   metadata-success/heartbeat-failure, missing IDs and empty lists. Verify partial
   catalog changes never reach the last complete snapshot. Hardware fault injection
   requires a separately approved test setup; no server software is installed here.
6. Observe several successful/failing cycles and a 15-minute metadata refresh.
   Record request heap and largest block before/after cleanup, confirm no steady
   decline, no overlapping jobs and continued Wi-Fi/VPN serial logs. Confirm a
   reboot retains the VPN identity but resets the RAM-only service snapshot.

Illustrative project log messages (these have not been observed on hardware):

```text
[I][pocket.boot]: Pocket Homelab Monitor V0.7: data freshness and fault handling.
[I][pocket.wifi]: Wi-Fi connected.
[I][pocket.wifi]: Status: CONNECTED | SSID: example-network | IP: 192.168.1.42
[W][pocket.wifi]: Wi-Fi disconnected; automatic reconnection is active.
[I][pocket.wifi]: Status: DISCONNECTED | scanning/retrying saved networks.
[I][pocket.tailscale]: Status: CONNECTED | IP: 100.64.0.42 | heap_free=<bytes> B | heap_largest=<bytes> B
```

## Verification status

- Initial directory inspection: only `.git/` and `.venv/` were present.
- V0.3 native USB logging and stable Wi-Fi at 8.5 dBm: **user verified**.
- V0.4 Tailscale connection and identity persistence: **user verified**, hostname
  `pocket-monitor`, IP `100.107.114.113`, tag `tag:pocket-monitor`.
- Before Kuma polling, the user measured approximately **88,704 bytes free heap**
  and a **73,728-byte largest block**. These are V0.4 runtime observations, not
  measurements of this new firmware.
- Toolchain: **ESPHome 2026.12.2 / ESP-IDF 6.1.1**, unchanged.
- V0.7 configuration validation and full ESP32-C3 compilation: **passed**,
  2026-12-25, using the existing ESPHome/ESP-IDF versions. The preexisting
  bootloader SDK-path mismatch was avoided by clearing its generated cache on
  the Mac. No device data was erased.
- Parser tests: **671 checks passed**, including the captured 731/24,354-byte
  payloads, malformed and truncated JSON, missing IDs, empty histories, all
  statuses, Unicode names, reordered timestamps and bound violations.
- HTTP reader tests: **26 checks passed**, including fragmented and prebuffered
  data, missing HTTP completion, Content-Length mismatch, oversized bodies,
  connectivity loss and deadline expiry, including a response arriving after
  a five-second connection.
- Freshness tests: **272 checks passed**, including atomic complete-snapshot
  publication, partial metadata/heartbeat failures, retained IDs/names/health/
  timestamps, all fault reasons, link-loss precedence, recovery, old-generation
  rejection, unsynchronized UTC, UNKNOWN health in a LIVE snapshot and 64-bit age.
  All three suites run with ASan/UBSan and compiler warnings treated as errors
  on the Mac: **969 total checks**.
- Working Wi-Fi (8.5 dBm), Tailscale (DERP 21, netcheck override disabled, four
  peers, verified TLS), diagnostics, HTTP reader/timing, parsing and local
  credentials: verified unchanged against pre-V0.7 content hashes. The Kuma
  package only adds the freshness header; root YAML only updates the boot banner.
  The new partition table is byte-for-byte identical to the previous build.
- User diagnostics before this phase confirmed the Kuma peer is present/online,
  within the peer limit, but a DERP/session issue still prevented TCP access after
  five seconds. The DERP-21 controlled diagnostic remains in place. No V0.7
  runtime result, successful API access or new free-heap measurement is claimed.
  This phase performed no upload, reset, NVS operation or policy change.

| Build measurement | Previous DERP-21 build | V0.7 freshness | Increase |
| --- | ---: | ---: | ---: |
| Static RAM, of 321,296 bytes | 117,322 (36.5%) | 119,042 (37.1%) | 1,720 bytes |
| Application image, of 1,835,008 bytes | 1,134,274 (61.8%) | 1,137,914 (62.0%) | 3,640 bytes |

The baseline is the working build archived before this phase in
`.esphome/baselines/before-v0.7/`. These are build-time
figures, not measured free heap. VPN diagnostics add no separate task or stack.
The HTTP task's 8 KiB stack, bounded JSON allocations and temporary HTTP buffers
are additional runtime costs; confirm the remaining heap on hardware.

Preserved app image: `.esphome/artifacts/v0.7/pocket-monitor.bin`
(**1,138,272 bytes**, including binary padding). Factory image in that same
directory: `firmware.factory.bin` (**1,203,808 bytes**);
retain it as an artifact, not as an NVS-preserving upload image. The app fits the
existing partition with about 38% free. The ELF, SDK settings, partition table and
memory report are preserved beside the app image. Artifacts contain credentials
and remain ignored by Git. Redacted logs: `.esphome/v0.7-config.log` and
`.esphome/v0.7-compile.log`.

Build diagnostics:

- Two ESPHome warnings: microlink's legacy `-I.../include` and `-I.../src` flags
  are ignored by the native toolchain. The component also registers its paths
  through `add_idf_component`, which supplies the headers used by this build.
- The full build also reported the existing upstream compiler warning:
  `ml_coord.c:131`, in `ml_coord_reserve_map_buffer`, reports
  `pointer 'p' may be used after 'realloc' [-Wuse-after-free]`. It is in the
  no-PSRAM buffer-reservation fallback; the inspected branch frees the original
  pointer after allocation failures. The warning is retained, no upstream patch
  is applied, and runtime memory safety has not been established by this build.
- Final compilation has no new project-code warnings or errors.
- Ninja reported an incompatible existing build-log version and rebuilt the
  affected generated outputs successfully. SDK Kconfig setup completed normally.

## Roadmap

| Version | Goal | Status |
| --- | --- | --- |
| V0.1 | Uptime Kuma status page and APIs | Complete, user verified |
| V0.2 | Development environment and initial firmware | Complete; USB logging user verified |
| V0.3 | Multiple saved Wi-Fi networks | Implemented; Wi-Fi stability user verified |
| V0.4 | Tailscale with restricted device permissions | Complete; connection and identity persistence user verified |
| V0.5 | Uptime Kuma JSON retrieval and parsing | Implemented, tested and compiled; hardware testing pending |
| V0.6 | Serial service monitoring | Implemented and compiled; hardware testing pending |
| V0.7 | Data freshness and fault handling | Implemented, host tested and compiled; hardware testing pending |
| Future display phase | I²C OLED display | Deferred |
| V0.8 | Multifunction button and navigation | Planned |
| V0.9 | Battery sensing and power management | Planned |
| V1.0 | Assembly and 3D-printed enclosure | Planned |

V0.7 stops at the tested, successful build for review and app-only upload
approval. OLED, buttons, battery sensing and sleep modes remain future work.
