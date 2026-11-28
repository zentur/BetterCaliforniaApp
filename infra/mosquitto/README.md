# Mosquitto + Home Assistant + Tailscale Funnel Setup (Mac Mini)

## 1. Create credentials & ACLs

```sh
cd infra/mosquitto
mkdir -p config data log
cp acl.conf.example config/acl.conf

# Generate strong passwords (never commit config/passwd!)
docker run --rm -v "$PWD/config:/mosquitto/config" eclipse-mosquitto:2 \
  mosquitto_passwd -c /mosquitto/config/passwd van
docker run --rm -v "$PWD/config:/mosquitto/config" eclipse-mosquitto:2 \
  mosquitto_passwd /mosquitto/config/passwd app
docker run --rm -v "$PWD/config:/mosquitto/config" eclipse-mosquitto:2 \
  mosquitto_passwd /mosquitto/config/passwd homeassistant
```

## 2. Start Mosquitto

```sh
docker compose up -d
```

## 3. Expose MQTTS for the LilyGO LTE-M Board via Tailscale Funnel

Because the ESP32-S3/SIM7080G cannot run Tailscale natively, expose Mosquitto's TCP port (`1883`) as **TLS-terminated TCP on port `8443`** using Tailscale Funnel (automatic Let's Encrypt certificate):

```sh
# Route public TLS on :8443 -> local Mosquitto TCP :1883
tailscale funnel --bg --tls-terminated-tcp=8443 tcp://127.0.0.1:1883

# Optional: also expose WebSockets on :443 so the React Native app works without Tailscale active
tailscale funnel --bg --https=443 http://127.0.0.1:9001

# Verify status
tailscale funnel status
```

- **Firmware `CONFIG_BCA_MQTT_URI`:** `mqtts://<macmini>.<tailnet>.ts.net:8443`
- **App WSS URL (with Funnel :443):** `wss://<macmini>.<tailnet>.ts.net`
- **App WS URL (private over Tailscale app on phone):** `ws://<macmini>.<tailnet>.ts.net:9001`

## 4. Connect Home Assistant

In Home Assistant → **Settings → Devices & Services → Add Integration → MQTT**:
- Broker: `127.0.0.1` (or `host.docker.internal` if HA runs in Docker)
- Port: `1883`
- Username: `homeassistant` + password from step 1
- Enable Discovery (prefix `homeassistant`) → **VW California t7** appears automatically once the LilyGO connects.
