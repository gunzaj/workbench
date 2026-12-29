# Hermes bridge for figOS

This small program runs on the Hermes mini PC (192.168.8.177). It connects the
**Hermes** app on the figOS board to Hermes on the mini PC:

1. You hold the screen (or the top button) on the board and talk.
2. The board sends the recording to this bridge over **figOS Link** (encrypted, on your local network).
3. The bridge turns the speech into text, asks Hermes, and sends the answer back.
4. The board plays a notification sound and shows what you said and what Hermes answered.

The figOS Link Python library is included in the `figlink/` folder, so nothing
needs to be downloaded. It uses only the Python standard library (Python 3.11 or newer).

## What the mini PC needs

- Python 3.11 or newer (`python3 --version`).
- `ffmpeg` (recommended, for decoding the board's audio): `sudo apt install ffmpeg`.
  If ffmpeg is missing, the bridge decodes the audio itself.
- Speech-to-text. The bridge picks the first one it finds:
  1. `STT_CMD` if you set it (see below).
  2. `WHISPER_URL` if you set it (an OpenAI-compatible transcription server).
  3. The `faster-whisper` Python package (`pip install faster-whisper`).
  4. The `faster-whisper` or `whisper` command (`pip install -U openai-whisper`).
- Hermes, installed so that `hermes chat -q "question"` prints an answer.

## Install

1. Copy `hermes-figos-bridge.zip` to the mini PC and unzip it:

       unzip hermes-figos-bridge.zip
       cd hermes-figos-bridge

2. Check that it starts (Ctrl-C stops it):

       python3 hermes_bridge.py

   The first time, it says "No board is paired yet". That is expected.

## Pair with the board (only once)

1. Stop the bridge if it is running (Ctrl-C).
2. On the board, open **Settings → Connected devices → Pair**.
3. On the mini PC, run:

       python3 hermes_bridge.py pair

   If the board is not found automatically, use the address shown on the board's Pair screen:

       python3 hermes_bridge.py pair BOARD_IP:PORT

4. The terminal shows a 6-digit code. If the board shows the same code, type `y` and press Enter.
5. On the board, allow **Hermes** for this computer if it asks.
6. Check the pairing:

       python3 hermes_bridge.py status

## Use it

1. Start the bridge: `python3 hermes_bridge.py`
2. On the board, open **Hermes** (or swipe left to the Hermes tile and tap it).
3. Hold the screen or the top button, speak, and let go. Slide left onto × before letting go to cancel.
4. Wait for "Thinking…". The answer appears and can be scrolled.

## Run it automatically (systemd user service)

1. Copy this folder to `~/hermes-figos-bridge` in your home folder.
2. Install the service:

       mkdir -p ~/.config/systemd/user
       cp ~/hermes-figos-bridge/hermes-figos-bridge.service ~/.config/systemd/user/
       systemctl --user daemon-reload
       systemctl --user enable --now hermes-figos-bridge

3. Keep it running when you are logged out:

       sudo loginctl enable-linger $USER

4. See the log:

       journalctl --user -u hermes-figos-bridge -f

If you need settings such as `STT_CMD`, put them in `~/.config/hermes-figos-bridge/bridge.env`,
one per line, for example `STT_CMD=...`, then run `systemctl --user restart hermes-figos-bridge`.

## Settings (environment variables)

| Variable | What it does |
|---|---|
| `STT_CMD` | Speech-to-text command. `{file}` is the 16 kHz mono WAV file; if `{file}` is missing, the file is added at the end. The command must print the text. |
| `WHISPER_URL` | OpenAI-compatible transcription URL, e.g. `http://127.0.0.1:8080/v1/audio/transcriptions`. |
| `WHISPER_API_KEY` | Key for `WHISPER_URL` (or `OPENAI_API_KEY`). |
| `WHISPER_MODEL` | Model name (default `small` for local Whisper, `whisper-1` for `WHISPER_URL`). |
| `STT_LANGUAGE` | Language code, default `en`. Empty means auto-detect. |
| `STT_TIMEOUT` | Seconds before speech-to-text gives up, default 180. |
| `HERMES_CMD` | Command that asks Hermes. `{prompt}` is replaced by the question; if missing, the question is added as the last argument. Default: `hermes chat -q {prompt}`. |
| `HERMES_STDIN` | Set to `1` if your Hermes command reads the question from standard input instead of an argument. |
| `HERMES_URL` | OpenAI-compatible chat URL, e.g. `http://127.0.0.1:8642/v1/chat/completions`. Used instead of `HERMES_CMD` when set. |
| `HERMES_API_KEY` | Key for `HERMES_URL` (or `API_SERVER_KEY`). |
| `HERMES_MODEL` | Model name sent to `HERMES_URL`, default `hermes`. |
| `HERMES_TIMEOUT` | Seconds before Hermes gives up, default 240. |
| `HERMES_NO_HINT` | Set to `1` to stop adding the "short plain-text answer for a small round screen" hint to each question. |
| `HERMES_BRIDGE_NAME` | Name shown on the board, default `Hermes mini PC`. |
| `HERMES_BRIDGE_DIR` | Where the pairing key is stored, default `~/.config/hermes-figos-bridge`. |

## If something goes wrong

- **Board says "Pair the mini PC"**: pair again (see above), and make sure Hermes is allowed for this computer in Settings → Connected devices.
- **Board says "Mini PC offline"**: the bridge is not running, or the mini PC and the board are not on the same network.
- **Board shows "Mini PC error: …"**: read the bridge log. It usually means speech-to-text or Hermes is missing or failed.
- Pairing data lives in `~/.config/hermes-figos-bridge/link`. Keep it private; deleting it means pairing again.
