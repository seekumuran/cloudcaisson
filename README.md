# Oakley VPS Tracker

> A wearable tracking and embedded-systems project exploring how compact sensors and electronics could be integrated into eyewear. This README covers the project's intent and design questions. Implementation details, specifications, and test results are marked `[TBD]` until confirmed.

> **Disclaimer:** This is an independent project. It is not affiliated with, endorsed by, or derived from Oakley, Luxottica, EssilorLuxottica, or any manufacturer of smart eyewear, and it does not use their proprietary technology.

## Contents

1. [Project Overview](#1-project-overview)
2. [Implementation Status](#2-implementation-status)
3. [Planned System Architecture](#3-planned-system-architecture)
4. [Tracking Approach](#4-tracking-approach)
5. [Embedded Systems and Firmware](#5-embedded-systems-and-firmware)
6. [Wearable Hardware Integration](#6-wearable-hardware-integration)
7. [Data Flow and Software](#7-data-flow-and-software)
8. [Power Management](#8-power-management)
9. [Testing and Validation](#9-testing-and-validation)
10. [Repository Structure](#10-repository-structure)
11. [Limitations and Future Scope](#11-limitations-and-future-scope)
12. [Credits and License](#12-credits-and-license)

## 1. Project Overview

The Oakley VPS Tracker explores whether a compact tracking device can be built into or mounted on eyewear. The project is concerned with the engineering problems that come with that goal: fitting electronics into a small, light, sweat-exposed form, keeping power use low enough for practical wear, and acquiring sensor data reliably enough to be useful.

Engineering goals:

- Acquire sensor data from a compact wearable platform `[TBD: sensors]`.
- Estimate position or motion from that data `[TBD: method]`.
- Keep the electronics light, cool, and protected from moisture.
- Transmit or log tracking data `[TBD: link and format]`.

The meaning of "VPS" is `[TBD: confirm the intended expansion, or retain the name as is]`.

## 2. Implementation Status

| Area | Status |
|---|---|
| Sensor acquisition | `[TBD]` |
| Tracking or positioning logic | `[TBD]` |
| Embedded controller and firmware | `[TBD]` |
| Wireless communication | `[TBD]` |
| Battery and power management | `[TBD]` |
| Companion app or dashboard | `[TBD]` |
| Mechanical integration in eyewear | `[TBD]` |
| Measured accuracy or runtime | Not yet measured |

## 3. Planned System Architecture

The architecture below is a proposed design. Subsystems marked `[TBD]` are not confirmed.

```text
Sensors -> embedded controller -> tracking logic -> wireless link -> companion app / log
                 ^
          battery + power management
```

Data exchanged between subsystems will be documented once the interfaces are confirmed.

## 4. Tracking Approach

Tracking technologies behave very differently, so the approach must be stated explicitly:

| Technology | What it measures | Limitations |
|---|---|---|
| GPS/GNSS | Absolute position | Needs sky view; power-hungry; poor indoors |
| Bluetooth proximity | Distance to a paired device (approximate) | Not a location; signal varies with body and environment |
| Accelerometer and gyroscope | Motion and orientation | Drifts over time without a reference |

Selected approach: `[TBD]`

If the selected approach is not GNSS, this project does not provide geographic position. Accuracy, drift, and update rate must be measured before any claim is made.

## 5. Embedded Systems and Firmware

| Item | Value |
|---|---|
| Microcontroller | `[TBD]` |
| Firmware language and toolchain | `[TBD]` |
| Sensor interfaces (I2C, SPI, UART) | `[TBD]` |
| Communication protocol | `[TBD]` |
| Sampling rate | `[TBD]` |
| Low-power modes | `[TBD]` |

Planned firmware responsibilities: sensor sampling, filtering and calibration `[TBD: method]`, state estimation `[TBD: method]`, data serialization, sensor-failure detection, and power-state handling.

## 6. Wearable Hardware Integration

Considerations for the eyewear form factor:

- **Space:** `[TBD: available volume in the frame or mount]`
- **Weight and balance:** `[TBD: measured mass and placement]`
- **Sensor placement:** the sensor's orientation and rigid attachment to the head or frame affect the measured motion.
- **Wiring and strain relief:** `[TBD]`
- **Battery placement and charging:** `[TBD]`
- **Moisture and sweat protection:** `[TBD]`
- **Repairability:** `[TBD]`

Whether the frame's structure or weather resistance is preserved has not been validated.

## 7. Data Flow and Software

```text
Sensor sampling -> filtering -> state estimation -> transmission / logging -> visualisation
```

This is the proposed data path. `[TBD: confirm each stage and its implementation.]`

Visualisation tool or dashboard: `[TBD]`

## 8. Power Management

| Parameter | Value | Basis |
|---|---|---|
| Battery type and capacity | `[TBD]` | Specified / measured |
| Operating voltage | `[TBD]` | Specified / measured |
| Average current draw | `[TBD]` | Measured / estimated |
| Estimated runtime | `[TBD]` | Measured / estimated |
| Charging method | `[TBD]` | Specified |
| Battery protection | `[TBD]` | Specified |

Label every value as measured, estimated, or a design target. Use the battery's specification only for its rated values.

## 9. Testing and Validation

| Test | Method | Reference | Result |
|---|---|---|---|
| Sensor accuracy and repeatability | `[TBD]` | `[TBD]` | Not yet performed |
| Tracking performance | `[TBD]` | `[TBD]` | Not yet performed |
| Connection and data-loss behaviour | `[TBD]` | n/a | Not yet performed |
| Battery endurance | `[TBD]` | n/a | Not yet performed |
| Mechanical stability and comfort | `[TBD]` | n/a | Not yet performed |
| Environmental limits | `[TBD]` | n/a | Not yet performed |

No accuracy, latency, runtime, or reliability figure has been recorded.

## 10. Repository Structure

Proposed layout, not yet confirmed:

```text
oakley-vps-tracker/
├── docs/
│   └── images/      # photos and diagrams
├── hardware/        # schematics, wiring, mechanical drawings
├── firmware/        # embedded code [TBD]
├── app/             # companion app or dashboard [TBD]
├── tests/           # test procedures and logs
└── README.md
```

## 11. Limitations and Future Scope

### Known Limitations
- No measured performance is reported in this document.
- Tracking method and accuracy are `[TBD]`.
- Environmental and comfort limits have not been tested.

### Future Work (not implemented)
- Better tracking accuracy and drift correction.
- Sensor fusion across inertial and other sources.
- Lower-power operation.
- Smaller hardware integration.
- Improved data visualisation.
- More reliable connectivity.
- Further validation and testing.

## 12. Credits and License

**Credits:** `[TBD: libraries, datasheets, or tools actually used]`

**License:** `[TBD: to be confirmed by the author]`
