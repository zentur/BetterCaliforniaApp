# BetterCaliforniaApp

Remote control & telemetry for the **VW California T7** camper unit using a **LilyGO T-SIM7080G-S3-Standard (H795)** (ESP32-S3 + SIM7080G LTE-M/NB-IoT/GNSS + BLE 5.0), **Mosquitto + Home Assistant** on a Mac Mini (via Tailscale Funnel), and a **React Native (Expo)** app.

Protocol knowledge & C codec/control engine credit: [`ckeller42/open-california`](https://github.com/ckeller42/open-california) (MIT license).

> **Safety notice:** Controlling vehicle hardware (especially the auxiliary air heater) happens at your own risk. Commands always enforce preconditions and report truthful state rather than assuming success.

## Architecture

```text
[React Native App (Expo)] <-- WSS / MQTT --> [Mac Mini: Mosquitto + Home Assistant]
                                                      ^
                                                      | Tailscale Funnel (TLS on :8443 -> :1883)
                                                      | LTE-M (Cat-M1) / WiFi (dev)
                                                      v
                                    [LilyGO T-SIM7080G-S3-Standard (H795)]
                                                      ^
                                                      | BLE 5.0 (bonded + periodic keep-alive)
                                                      v
                                       [VW California T7 Camper Unit]
```

## Repository layout

- [`firmware/`](firmware/) — ESP-IDF (v5.5, target `esp32s3`) firmware for the LilyGO T-SIM7080G-S3-Standard (H795)
- [`infra/mosquitto/`](infra/mosquitto/) — Mosquitto broker config, ACL template, Docker Compose, and Tailscale Funnel setup for the Mac Mini
- [`app/`](app/) — Expo React Native (TypeScript) mobile app

## Phases

1. **Phase 1 (Current):** Board bring-up (SIM7080G UART/AT/PWRKEY, battery ADC, WiFi + MQTT + HA Discovery) + Expo app cockpit & Mosquitto/Tailscale setup
2. **Phase 2:** VW California T7 BLE integration (`cali_core` codec & control, passkey pairing, `1003` heartbeat, air heater control, configurable periodic keep-alive poll)
3. **Phase 3:** LTE-M (Cat-M1) transport via SIM7080G (`esp_modem` PPP / MQTTS over Tailscale Funnel :8443) + GPS location reporting
4. **Phase 4:** Extended vehicle controls (cooler, camping mode, lighting) & notifications
