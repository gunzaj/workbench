# figOS Hermes

Custom figOS firmware for the Waveshare ESP32-S3-Touch-AMOLED-1.75C, plus the Hermes Linux mini PC bridge.

## What it does

The board gets three extra apps and tiles, and Weather can use Paphos, Limassol, or Nicosia:

- **Hermes** — hold the screen (or the top button) and talk. The recording goes to the mini PC over encrypted local **figOS Link**. The board shows what you said and what Hermes answered.
- **Bitcoin** — USD and EUR price plus the block height from `mempool.space`. No API key.
- **Homey** — dining, living, and kitchen lights plus the Dreame vacuum, talking straight to Homey Pro on the LAN.
- **Weather** — the usual figOS cities, plus Paphos, Limassol, and Nicosia.

<!-- Add a quick phone photo or GIF here -->

## Why I built it

I wanted the round Waveshare screen on the desk to talk to Hermes, show Bitcoin, and tap Homey lights without opening a phone.

## How to run it

You need the Waveshare ESP32-S3-Touch-AMOLED-1.75C, a Chrome or Edge computer with USB, and the Hermes mini PC on the same LAN (`192.168.8.177` in this setup).

### What's in this folder

| Path | What it is |
|---|---|
| [`firmware/figos-waveshare-1.75c-custom-app.bin`](firmware/figos-waveshare-1.75c-custom-app.bin) | Prebuilt custom **app-only** firmware (3,965,648 bytes). Flash at `0x20000`. |
| [`figos-custom/`](figos-custom/) | Custom C apps (`apps/bitcoin/`, `apps/hermes/`, `apps/homey/`), the three modified upstream files, and [`figos-upstream-b82f042.patch`](figos-custom/figos-upstream-b82f042.patch) against [figOS](https://github.com/lcoutodemos/figOS) commit `b82f042`, built with ESP-IDF v5.5.2. |
| [`hermes-figos-bridge/`](hermes-figos-bridge/) | Python **figOS Link** bridge for the mini PC (`hermes_bridge.py`, `figlink/`, systemd unit). |

Check the firmware before you flash:

```bash
sha256sum firmware/figos-waveshare-1.75c-custom-app.bin
```

Expected SHA-256:

```
1d6a28f1e7d4864deb42fbd23db835f61d5fd2e002a7efed125f8986c6d602d5
```

### Part 1: Flash the firmware

This image is the app partition only. The board should already have a figOS bootloader and partition table.

1. Download [`firmware/figos-waveshare-1.75c-custom-app.bin`](firmware/figos-waveshare-1.75c-custom-app.bin).
2. Plug the board into USB.
3. Open Chrome or Edge at [https://espressif.github.io/esptool-js/](https://espressif.github.io/esptool-js/).
4. Set **Baudrate** to `460800` and connect to the board.
5. Add the `.bin` file with **Flash Address** `0x20000`.
6. Leave **Erase all** **unchecked**.
7. Click **Program**, then **Reset**.

### Part 2: Set up the bridge on the mini PC

The bridge turns the board's recording into text, asks Hermes, and sends the answer back. Copy [`hermes-figos-bridge/`](hermes-figos-bridge/) to the mini PC first (for example `~/hermes-figos-bridge`).

1. Install what the mini PC needs:

```bash
sudo apt install ffmpeg
pip install faster-whisper
python3 --version   # 3.11 or newer
hermes chat -q "hello"
```

`hermes chat -q "hello"` should print an answer.

2. Pair once. Stop the bridge if it is running.

On the board: **Settings → Connected devices → Pair**.

On the mini PC:

```bash
cd ~/hermes-figos-bridge
python3 hermes_bridge.py pair
```

If the board is not found automatically, use the address on the board's Pair screen:

```bash
python3 hermes_bridge.py pair BOARD_IP:PORT
```

The terminal shows a 6-digit code. If the board shows the same code, type `y` and press Enter. Allow **Hermes** for this computer if the board asks.

3. Check pairing, then start the bridge:

```bash
python3 hermes_bridge.py status
python3 hermes_bridge.py
```

Ctrl-C stops it. More detail is in [`hermes-figos-bridge/README.md`](hermes-figos-bridge/README.md).

### Part 3: Auto-start in the background (`systemd`)

The unit file expects the bridge at `~/hermes-figos-bridge`.

1. Copy the folder and install the user service:

```bash
mkdir -p ~/.config/systemd/user
cp ~/hermes-figos-bridge/hermes-figos-bridge.service ~/.config/systemd/user/
systemctl --user daemon-reload
systemctl --user enable --now hermes-figos-bridge
```

2. Keep it running when you are logged out:

```bash
sudo loginctl enable-linger $USER
```

3. Watch the log:

```bash
journalctl --user -u hermes-figos-bridge -f
```

Optional settings such as `STT_CMD` go in `~/.config/hermes-figos-bridge/bridge.env`, one per line. Then run `systemctl --user restart hermes-figos-bridge`.

### Homey Pro (optional)

Homey credentials stay on the board. From a figOS checkout, with the board on USB:

```bash
bin/figos-board set homey/host 192.168.1.50
bin/figos-board set homey/token
bin/figos-board set homey/dining DEVICE_ID
bin/figos-board set homey/living DEVICE_ID
bin/figos-board set homey/kitchen DEVICE_ID
bin/figos-board set homey/vacuum DEVICE_ID
```

`homey/token` is asked for and not shown. Use a Homey API key with device read and control rights.

### Using Hermes on the board

1. Start the bridge (or leave the systemd service running).
2. On the board, open **Hermes**, or swipe left to the Hermes tile and tap it.
3. Hold the screen or the top button, speak, and let go. Slide left onto × before letting go to cancel.
4. Wait for "Thinking…". The answer appears and can be scrolled.

### Quick troubleshooting

- **Board says "Pair the mini PC"**: pair again, and make sure Hermes is allowed for this computer in **Settings → Connected devices**.
- **Board says "Mini PC offline"**: the bridge is not running, or the mini PC and the board are not on the same network.
- **Board shows "Mini PC error: …"**: read the bridge log. It usually means speech-to-text or Hermes is missing or failed.
- Pairing data lives in `~/.config/hermes-figos-bridge/link`. Keep it private. Deleting it means pairing again.

### Secrets

No secrets or API keys are committed in this folder. Homey Pro credentials stay on-device via `bin/figos-board set`. Pairing keys stay in `~/.config/hermes-figos-bridge/link`. Optional Whisper or Hermes HTTP keys belong in the environment or in `bridge.env` on the mini PC, not in git.

## Status

Active
