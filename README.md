# Digital CAT

Kenwood **TS-2000** compatible CAT rig-control overlay app (`.app`) for [`armel/uv-k1-k5v3-firmware-custom`](https://github.com/armel/uv-k1-k5v3-firmware-custom) (Quansheng UV-K5 V3 / UV-K1 / PY32F071 + external SPI Flash) — for **FM digital modes** and general CAT rig control.

> **Note:** Audio I/O uses the separate K1 (Kenwood 2-pin) connector. This overlay handles CAT control over USB-C (CDC). Because the UV-K5 BK4819 transceiver IC is **FM-only for TX**, `USB` and `AM` modes are **RX-only** (non-FM TX is blocked).

## Features

- **Zero main-firmware changes:** Runs as a standalone modal overlay app (`DigitalCAT.app`, 2744 B / 4096 B, **66%** of the 4 KiB overlay budget, API level 5).
- **Automatic state management:** Dual-watch, scanning, and battery save are suspended while running. AF is forced open (squelch open) to avoid clipping digital mode preambles. On `EXIT`, TX is stopped and saved radio state is restored.
- **Exclusive serial ownership:** Automatically locks out the resident command parser and K5Viewer while active; uses USB-C CDC (`USB`).
- **TX safety guards:**
  - **25 s hardware TOT** (`CAT_TOT_MS` in `digitalcat_app.c`) automatically drops TX and returns to RX.
  - **Link / error guard** immediately stops TX on a serial error / USB re-enumeration, or if USB DTR drops (for hosts that assert DTR at TX start).
  - **FM-only & `tx_state()` check** blocks non-FM TX and restricted bands.
  - **`EXIT` key** immediately stops TX and restores the radio.

## Directory Structure

```text
f4hwn-digital-cat-app/
├── .gitignore
├── LICENSE
├── README.md
└── App/apps/digitalcat/
    ├── app.ld
    ├── build.sh
    └── digitalcat_app.c
```

## Supported CAT Commands (TS-2000, `;` terminated)

| Command | Response | Description |
|---|---|---|
| `ID;` | `ID020;` | Kenwood TS-2000 transceiver ID |
| `FA;` / `FA<11d>;` | `FA<11d>;` / — | Get / set VFO A frequency (Hz, mapped to 10 Hz units) |
| `FB;` / `FB<11d>;` | `FB<11d>;` / — | Get / set VFO B frequency (mapped to VFO A) |
| `FR;` / `FR0;` | `FR0;` / — | Get / select RX VFO (VFO A only; others → `?;`) |
| `MD;` / `MD<n>;` | `MD<n>;` / — | Mode: `2`=USB, `4`=FM, `5`=AM (`1`=LSB → `?;`) |
| `IF;` | 38-byte frame | Standard TS-2000 status response |
| `TX;` / `TX0;` / `TX1;` | — | Key PTT ON (FM only, guarded by TOT & link) |
| `RX;` | — | Unkey PTT OFF |
| `SM0;` | `SM00000`–`SM00030;` | RSSI S-meter readout |
| `RM;` | `RM10000;RM30000;` | Dummy SWR/ALC meters (no hardware sensor) |
| `<unknown>;` | `?;` | Error response |

## Controls

- **`EXIT`**: Stop TX (if active), restore radio state, return to main firmware

## Build

Copy `App/apps/digitalcat/` into an `armel/uv-k1-k5v3-firmware-custom` checkout, then build:

```bash
# Using the upstream Docker build script
./compile-app.sh digitalcat

# Or directly with arm-none-eabi-gcc installed
cd App/apps/digitalcat
./build.sh
```

Output: `DigitalCAT.app` (loaded via `App/apps/install_app.py` into the external SPI Flash app pool).

## Safety Testing Checklist

Before connecting an antenna, verify with a **dummy load**:

1. `ID;` returns `ID020;`.
2. `FA;` returns current frequency; `FA00433500000;` updates display and `IF;`.
3. `MD4;` / `MD2;` / `MD5;` switch `FM` / `USB` / `AM`; `MD1;` returns `?;`.
4. `TX;` keys TX with TOT countdown bar; `RX;` returns to RX immediately.
5. **TOT test:** Send `TX;` without `RX;` and confirm auto-stop after 25 s (`TOT STOP`).
6. **Disconnect guard:** Close serial port (drop DTR) during TX and confirm immediate RX (`LINK DROP`).
7. **EXIT test:** Press `EXIT` during TX and confirm immediate stop and return to main screen.

## License

Apache License 2.0 (see [LICENSE](LICENSE)).
