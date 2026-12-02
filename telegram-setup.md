# Telegram alerts

The Node-RED flow sends ESP32 alert events to Telegram. On Termux, keep the
Telegram bot token in the private `$HOME/.env` file; the ESP32 only needs the
Node-RED URL and a separate device API key.

## 1. Create a Telegram bot

1. In Telegram, message `@BotFather` and send `/newbot`.
2. Save the bot token privately. Do not commit it or put it in ESP32 firmware.
3. Open the new bot and send it `/start`.
4. Open `https://api.telegram.org/bot<TELEGRAM_BOT_TOKEN>/getUpdates` and find
   `message.chat.id` in the response. Replace the placeholder locally and keep
   the URL private because it contains your bot token.

## 2. Configure and start Node-RED

Install Termux from [F-Droid](https://f-droid.org/en/packages/com.termux/) or
the [official GitHub releases](https://github.com/termux/termux-app/releases);
the Play Store version is not maintained. In the Termux app, run:

```sh
pkg update && pkg upgrade
pkg install coreutils nano nodejs openssl curl
npm install -g node-red
mkdir -p "$HOME/.node-red"
```

Transfer [settings.js](./node-red/settings.js) and
[flows.json](./node-red/flows.json) from this project into `$HOME/.node-red/`
on the phone. The settings file selects `flows.json` and allows access from
other devices on the trusted local network. Restart Node-RED after updating it.
Create `$HOME/.env` with `nano "$HOME/.env"` and set
`NODE_RED_ADMIN_USER`, `NODE_RED_ADMIN_PASSWORD_HASH`,
`NODE_RED_CREDENTIAL_SECRET`, `TELEGRAM_BOT_TOKEN`, `TELEGRAM_CHAT_ID`, and
`DEVICE_API_KEY`. Generate the password hash with `node-red admin hash-pw`;
generate separate values for `NODE_RED_CREDENTIAL_SECRET` and `DEVICE_API_KEY`
using `openssl rand -hex 32`.

Start Node-RED with the environment loaded:

```sh
set -a
. "$HOME/.env"
set +a
node-red
```

On another device on the same Wi-Fi, open
`http://<PHONE-IP>:1880` and sign in. To find the phone's IP, check its Wi-Fi
network details; reserve that address in the router so it does not change.
Keep Termux unrestricted by Android battery optimization and keep the phone
powered. Android may otherwise stop Node-RED in the background.

For automatic startup, install **Termux:Boot** from the same source as Termux,
install its API package with `pkg install termux-api`, then run
`mkdir -p ~/.termux/boot` and create `~/.termux/boot/start-node-red`:

```sh
#!/data/data/com.termux/files/usr/bin/sh
termux-wake-lock
set -a
. "$HOME/.env"
set +a
node /data/data/com.termux/files/usr/bin/node-red
```

Make the script executable with `chmod +x ~/.termux/boot/start-node-red`.

The editor and webhook use HTTP, so keep port 1880 on a trusted local network.
Do not forward it from your router to the public internet.

## 3. Configure the ESP32

In `idf.py menuconfig`, open **Plant watering controller** and set:

- **Node-RED alert URL**: `http://10.78.96.134:1880/plant-alert`
- **Node-RED device API key**: the same value as `DEVICE_API_KEY` in `.env`

Keep the phone's LAN IP stable (for example, reserve it in your router),
then rebuild and flash the ESP32. The firmware sends pump start/stop and
Wi-Fi-connected events to Node-RED, which forwards them to Telegram.
The flow prefixes pump and Wi-Fi alerts with relevant emojis.

The webhook accepts JSON such as `{"event":"Pump started"}` and requires the
matching `X-Device-Key` header. The ESP32 firmware sends these events from a
background task so Telegram/network delays do not block pump safety checks.

You can test Telegram delivery from Termux before flashing:

```sh
curl -X POST "http://localhost:1880/plant-alert" \
  -H "Content-Type: application/json" \
  -H "X-Device-Key: 34e4c5982ae174e6688e1bd6dc0e794d5ea8a0665b765a681e76eba294ad5acb" \
  -d '{"event":"Test alert"}'
```

Replace `<DEVICE_API_KEY>` with the value from `.env`. A successful request
returns `{"ok":true}` and sends the test message to Telegram.
