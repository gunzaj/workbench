#!/usr/bin/env python3
"""Hermes bridge for figOS: receives voice notes from the Hermes app on the figOS board,
transcribes them, asks Hermes, and sends the answer back over figOS Link.

    python3 hermes_bridge.py pair [HOST:PORT]   # first run: pair with the board (6-digit code)
    python3 hermes_bridge.py                   # run the bridge
    python3 hermes_bridge.py status            # show paired boards

Pure standard library (Python 3.11+). The figOS Link host library is bundled in ./figlink.
"""
from __future__ import annotations

import asyncio
import json
import logging
import os
import shlex
import shutil
import subprocess
import sys
import tempfile
import time
import urllib.error
import urllib.request
import uuid
import wave
from pathlib import Path

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))

from figlink import Host, PairError  # noqa: E402

APP = "hermes"
VOICE_PATH = "hermes/voice"
REPLY_PATH = "hermes/reply"
BODY_LIMIT = 3800          # figOS Link durable body limit (live messages allow 4000)
REPLY_TTL_MS = 10 * 60 * 1000
STATE_DIR = Path(os.environ.get("HERMES_BRIDGE_DIR", str(Path.home() / ".config" / "hermes-figos-bridge")))
HOST_NAME = os.environ.get("HERMES_BRIDGE_NAME", "Hermes mini PC")

log = logging.getLogger("hermes-bridge")


def env(name: str, default: str = "") -> str:
    return os.environ.get(name, default).strip()


def env_float(name: str, default: float) -> float:
    try:
        return float(env(name) or default)
    except ValueError:
        return default


# ---------------------------------------------------------------- audio

def to_wav16k(data: bytes, codec: str, workdir: Path) -> Path:
    """Write the upload as a 16 kHz mono 16-bit WAV. IMA ADPCM (what the Hermes app sends)
    is decoded by ffmpeg when available, otherwise by the pure-Python decoder below."""
    src = workdir / "upload.bin"
    src.write_bytes(data)
    out = workdir / "voice.wav"
    if data[:4] == b"RIFF" and data[8:12] == b"WAVE":
        fmt = int.from_bytes(data[20:22], "little")
        if fmt == 1:  # plain PCM
            channels = int.from_bytes(data[22:24], "little")
            rate = int.from_bytes(data[24:28], "little")
            bits = int.from_bytes(data[34:36], "little")
            if channels == 1 and rate == 16000 and bits == 16:
                out.write_bytes(data)
                return out
        if shutil.which("ffmpeg"):
            _ffmpeg(src, out)
            return out
        if fmt == 0x11:
            samples, rate = decode_ima_wav(data)
            write_wav(out, samples, rate)
            if rate != 16000:
                raise RuntimeError(f"audio is {rate} Hz and ffmpeg is not installed to resample it")
            return out
        raise RuntimeError(f"unsupported WAV format {fmt}; install ffmpeg")
    # raw PCM, 16 kHz mono 16-bit
    if codec in ("", "pcm", "pcm16", "s16le"):
        write_wav(out, data[: len(data) // 2 * 2], 16000)
        return out
    raise RuntimeError(f"unknown audio codec {codec!r}")


def _ffmpeg(src: Path, out: Path) -> None:
    subprocess.run(["ffmpeg", "-nostdin", "-hide_banner", "-loglevel", "error", "-y", "-i", str(src),
                    "-ac", "1", "-ar", "16000", "-sample_fmt", "s16", str(out)],
                   check=True, timeout=60, capture_output=True)


def write_wav(path: Path, pcm: bytes, rate: int) -> None:
    with wave.open(str(path), "wb") as w:
        w.setnchannels(1)
        w.setsampwidth(2)
        w.setframerate(rate)
        w.writeframes(pcm)


_IMA_STEP = [
    7, 8, 9, 10, 11, 12, 13, 14, 16, 17, 19, 21, 23, 25, 28, 31, 34, 37, 41, 45, 50, 55, 60, 66, 73, 80, 88, 97,
    107, 118, 130, 143, 157, 173, 190, 209, 230, 253, 279, 307, 337, 371, 408, 449, 494, 544, 598, 658, 724, 796,
    876, 963, 1060, 1166, 1282, 1411, 1552, 1707, 1878, 2066, 2272, 2499, 2749, 3024, 3327, 3660, 4026, 4428,
    4871, 5358, 5894, 6484, 7132, 7845, 8630, 9493, 10442, 11487, 12635, 13899, 15289, 16818, 18500, 20350,
    22385, 24623, 27086, 29794, 32767]
_IMA_INDEX = [-1, -1, -1, -1, 2, 4, 6, 8, -1, -1, -1, -1, 2, 4, 6, 8]


def _ima_nibble(code: int, pred: int, index: int) -> tuple[int, int]:
    step = _IMA_STEP[index]
    diff = step >> 3
    if code & 4:
        diff += step
    if code & 2:
        diff += step >> 1
    if code & 1:
        diff += step >> 2
    pred = pred - diff if code & 8 else pred + diff
    pred = max(-32768, min(32767, pred))
    index = max(0, min(88, index + _IMA_INDEX[code]))
    return pred, index


def decode_ima_wav(data: bytes) -> tuple[bytes, int]:
    """Decode a mono IMA ADPCM WAV (block-aligned, as written by the figOS Notes/Hermes encoder)."""
    pos, fmt, rate, align, chunks = 12, None, 16000, 0, {}
    while pos + 8 <= len(data):
        cid = data[pos:pos + 4]
        size = int.from_bytes(data[pos + 4:pos + 8], "little")
        body = data[pos + 8:pos + 8 + size]
        if cid == b"fmt ":
            fmt = int.from_bytes(body[0:2], "little")
            channels = int.from_bytes(body[2:4], "little")
            rate = int.from_bytes(body[4:8], "little")
            align = int.from_bytes(body[12:14], "little")
            if channels != 1:
                raise RuntimeError("only mono audio is supported")
        elif cid == b"data":
            chunks["data"] = body
        pos += 8 + size + (size & 1)
    if fmt != 0x11 or "data" not in chunks or align < 5:
        raise RuntimeError("not a mono IMA ADPCM WAV")
    audio = chunks["data"]
    out = bytearray()
    for start in range(0, len(audio) - 3, align):
        block = audio[start:start + align]
        pred = int.from_bytes(block[0:2], "little", signed=True)
        index = min(88, block[2])
        out += pred.to_bytes(2, "little", signed=True)
        for byte in block[4:]:
            for code in (byte & 0x0F, byte >> 4):
                pred, index = _ima_nibble(code, pred, index)
                out += pred.to_bytes(2, "little", signed=True)
    return bytes(out), rate


# ---------------------------------------------------------------- speech to text

def _run(argv: list[str], timeout: float, stdin: str | None = None) -> str:
    log.info("run: %s", " ".join(shlex.quote(a) for a in argv))
    p = subprocess.run(argv, input=stdin, capture_output=True, text=True, timeout=timeout)
    if p.returncode != 0:
        raise RuntimeError(f"{argv[0]} exited {p.returncode}: {(p.stderr or p.stdout).strip()[-400:]}")
    return p.stdout


def _fill(template: str, **values: str) -> tuple[list[str], bool]:
    """Split a command template. Returns (argv, used_placeholder)."""
    parts = shlex.split(template)
    used = False
    out = []
    for part in parts:
        for key, value in values.items():
            token = "{" + key + "}"
            if token in part:
                part = part.replace(token, value)
                used = True
        out.append(part)
    return out, used


def transcribe(wav: Path, workdir: Path) -> str:
    timeout = env_float("STT_TIMEOUT", 180)
    language = env("STT_LANGUAGE", "en")

    cmd = env("STT_CMD")
    if cmd:
        argv, used = _fill(cmd, file=str(wav), dir=str(workdir))
        if not used:
            argv.append(str(wav))
        return _clean_transcript(_run(argv, timeout))

    url = env("WHISPER_URL")
    if url:
        return _clean_transcript(_whisper_http(url, wav, language, timeout))

    try:
        import faster_whisper  # type: ignore
    except Exception:
        faster_whisper = None
    if faster_whisper is not None:
        model_name = env("WHISPER_MODEL", "small")
        global _FW_MODEL
        if _FW_MODEL is None:
            _FW_MODEL = faster_whisper.WhisperModel(model_name, device=env("WHISPER_DEVICE", "auto"),
                                                    compute_type=env("WHISPER_COMPUTE", "int8"))
        segments, _info = _FW_MODEL.transcribe(str(wav), language=language or None, vad_filter=True)
        return _clean_transcript(" ".join(s.text.strip() for s in segments))

    for cli in ("faster-whisper", "whisper"):
        exe = shutil.which(cli)
        if not exe:
            continue
        outdir = workdir / "stt"
        outdir.mkdir(exist_ok=True)
        argv = [exe, str(wav), "--model", env("WHISPER_MODEL", "small"), "--output_dir", str(outdir),
                "--output_format", "txt"]
        if language:
            argv += ["--language", language]
        _run(argv, timeout)
        txt = outdir / (wav.stem + ".txt")
        if not txt.exists():
            found = sorted(outdir.glob("*.txt"))
            if not found:
                raise RuntimeError(f"{cli} produced no transcript")
            txt = found[0]
        return _clean_transcript(txt.read_text(encoding="utf-8", errors="replace"))

    raise RuntimeError("No speech-to-text found. Set STT_CMD, install faster-whisper or whisper, or set WHISPER_URL.")


_FW_MODEL = None


def _whisper_http(url: str, wav: Path, language: str, timeout: float) -> str:
    """OpenAI-compatible /v1/audio/transcriptions (OpenAI, whisper.cpp server, speaches, ...)."""
    boundary = uuid.uuid4().hex
    fields = {"model": env("WHISPER_MODEL", "whisper-1"), "response_format": "json"}
    if language:
        fields["language"] = language
    body = bytearray()
    for k, v in fields.items():
        body += f"--{boundary}\r\nContent-Disposition: form-data; name=\"{k}\"\r\n\r\n{v}\r\n".encode()
    body += (f"--{boundary}\r\nContent-Disposition: form-data; name=\"file\"; filename=\"voice.wav\"\r\n"
             "Content-Type: audio/wav\r\n\r\n").encode()
    body += wav.read_bytes() + f"\r\n--{boundary}--\r\n".encode()
    headers = {"Content-Type": f"multipart/form-data; boundary={boundary}"}
    key = env("WHISPER_API_KEY") or env("OPENAI_API_KEY")
    if key:
        headers["Authorization"] = f"Bearer {key}"
    req = urllib.request.Request(url, data=bytes(body), headers=headers, method="POST")
    with urllib.request.urlopen(req, timeout=timeout) as r:
        raw = r.read().decode("utf-8", "replace")
    try:
        return str(json.loads(raw).get("text", ""))
    except json.JSONDecodeError:
        return raw


def _clean_transcript(text: str) -> str:
    lines = [ln.strip() for ln in text.replace("\r", "").split("\n")]
    # whisper CLIs print progress lines such as "[00:00.000 --> 00:02.000]  hello"
    cleaned = []
    for ln in lines:
        if not ln or ln.startswith(("Detecting language", "Processing", "Warning")):
            continue
        if ln.startswith("[") and "]" in ln and "-->" in ln:
            ln = ln.split("]", 1)[1].strip()
        cleaned.append(ln)
    return " ".join(cleaned).strip()


# ---------------------------------------------------------------- Hermes

SYSTEM_HINT = ("You are answering on a small round 466x466 watch-like screen. "
               "Reply in plain text, no markdown, no tables, no code blocks, at most about 120 words.")


def ask_hermes(prompt: str) -> str:
    timeout = env_float("HERMES_TIMEOUT", 240)
    full = prompt if env("HERMES_NO_HINT") else f"{SYSTEM_HINT}\n\n{prompt}"

    url = env("HERMES_URL")
    if url:
        return _hermes_http(url, full, timeout)

    cmd = env("HERMES_CMD")
    if not cmd:
        exe = shutil.which("hermes") or str(Path.home() / ".local" / "bin" / "hermes")
        cmd = f"{shlex.quote(exe)} chat -q {{prompt}}"
    argv, used = _fill(cmd, prompt=full)
    stdin = None
    if not used:
        if env("HERMES_STDIN"):
            stdin = full
        else:
            argv.append(full)
    return _clean_reply(_run(argv, timeout, stdin))


def _hermes_http(url: str, prompt: str, timeout: float) -> str:
    """OpenAI-compatible chat completions endpoint (for example the Hermes API server)."""
    payload = json.dumps({"model": env("HERMES_MODEL", "hermes"),
                          "messages": [{"role": "user", "content": prompt}],
                          "stream": False}).encode()
    headers = {"Content-Type": "application/json"}
    key = env("HERMES_API_KEY") or env("API_SERVER_KEY")
    if key:
        headers["Authorization"] = f"Bearer {key}"
    req = urllib.request.Request(url, data=payload, headers=headers, method="POST")
    with urllib.request.urlopen(req, timeout=timeout) as r:
        data = json.loads(r.read().decode("utf-8", "replace"))
    try:
        return _clean_reply(str(data["choices"][0]["message"]["content"]))
    except (KeyError, IndexError, TypeError):
        return _clean_reply(json.dumps(data))


def _clean_reply(text: str) -> str:
    text = text.replace("\r", "").strip()
    # Drop ANSI colour codes some CLIs print.
    import re
    text = re.sub(r"\x1b\[[0-9;?]*[A-Za-z]", "", text)
    return text.strip()


# ---------------------------------------------------------------- reply size

def build_reply(reply_id: str, transcript: str, reply: str, error: str | None = None) -> bytes:
    """JSON that always fits the durable message limit, cut on character boundaries."""
    def encode(t: str, r: str, e: str | None) -> bytes:
        obj: dict[str, str] = {"id": reply_id, "transcript": t, "reply": r}
        if e:
            obj["error"] = e
        return json.dumps(obj, ensure_ascii=False, separators=(",", ":")).encode("utf-8")

    transcript = transcript.strip()
    reply = reply.strip()
    if len(transcript.encode()) > 600:
        transcript = _cut_bytes(transcript, 597) + "…"
    body = encode(transcript, reply, error)
    if len(body) <= BODY_LIMIT:
        return body
    lo, hi = 0, len(reply)
    while lo < hi:
        mid = (lo + hi + 1) // 2
        if len(encode(transcript, reply[:mid].rstrip() + "…", error)) <= BODY_LIMIT:
            lo = mid
        else:
            hi = mid - 1
    return encode(transcript, reply[:lo].rstrip() + "…", error)


def _cut_bytes(text: str, limit: int) -> str:
    raw = text.encode("utf-8")[:limit]
    return raw.decode("utf-8", "ignore")


# ---------------------------------------------------------------- bridge

class Bridge:
    def __init__(self, host: Host) -> None:
        self.host = host
        self.loop = asyncio.get_running_loop()
        self.queue: asyncio.Queue = asyncio.Queue()
        self.seen: set[str] = set()
        host.serve(APP, on_message=self.on_message)

    def on_message(self, m) -> None:
        """Live and durable messages from the board. Durable voice files arrive here too."""
        if m.path != VOICE_PATH:
            log.info("ignoring %s %s", m.app, m.path)
            return
        if m.left_ms() <= 0:
            log.info("voice note %s expired before it was handled", m.msg_id)
            return
        key = f"{m.device.id}:{m.msg_id}"
        if key in self.seen:
            return
        self.seen.add(key)
        if len(self.seen) > 500:
            self.seen.clear()
        self.queue.put_nowait((m.device.id, bytes(m.body), m.meta))

    def send(self, device_id: str, body: bytes) -> None:
        self.host.queue(device_id, APP, REPLY_PATH, body, ttl_ms=REPLY_TTL_MS)
        log.info("queued reply (%d bytes)", len(body))

    async def worker(self) -> None:
        while True:
            device_id, data, meta = await self.queue.get()
            try:
                await asyncio.to_thread(self.handle, device_id, data, meta)
            except Exception:
                log.exception("handling a voice note failed")

    def handle(self, device_id: str, data: bytes, meta) -> None:
        info: dict = {}
        if meta:
            try:
                info = json.loads(bytes(meta).decode("utf-8"))
            except Exception:
                info = {}
        reply_id = str(info.get("id", ""))
        codec = str(info.get("codec", ""))
        log.info("voice note: %d bytes, id=%s, codec=%s", len(data), reply_id or "-", codec or "-")
        transcript = ""
        try:
            with tempfile.TemporaryDirectory(prefix="hermes-figos-") as tmp:
                wav = to_wav16k(data, codec, Path(tmp))
                transcript = transcribe(wav, Path(tmp))
            if not transcript:
                body = build_reply(reply_id, "", "", "I didn't hear anything. Hold and try again.")
            else:
                log.info("transcript: %s", transcript)
                reply = ask_hermes(transcript) or "(Hermes returned an empty answer.)"
                body = build_reply(reply_id, transcript, reply)
        except subprocess.TimeoutExpired as e:
            body = build_reply(reply_id, transcript, "", f"Timed out after {int(e.timeout or 0)} s.")
        except Exception as e:
            log.exception("voice note failed")
            body = build_reply(reply_id, transcript, "", f"Mini PC error: {e}"[:300])
        # queue() touches host state: run it on the event loop thread.
        self.loop.call_soon_threadsafe(self.send, device_id, body)

    async def run(self) -> None:
        devices = self.host.devices()
        if not devices:
            log.warning("No board is paired yet. Run: python3 hermes_bridge.py pair")
        else:
            log.info("paired boards: %s", ", ".join(d.name for d in devices))
        await self.host.start()
        log.info("Hermes bridge running as %r on port %d", HOST_NAME, self.host.port)
        asyncio.create_task(self.worker())
        await asyncio.Event().wait()


async def open_host() -> Host:
    STATE_DIR.mkdir(parents=True, exist_ok=True)
    return await Host.open(app_id="dev.gunther.hermes-figos-bridge", name=HOST_NAME, key_store="file",
                           data_dir=str(STATE_DIR / "link"), log=lambda line: log.info("[link] %s", line))


async def pair(address: str | None) -> int:
    host = await open_host()
    await host.start()
    print("On the board: Settings → Connected devices → Pair.")
    print("The board and this terminal will show the same 6-digit code.")
    if address:
        print(f"Connecting to the board at {address} …")
    else:
        print("Looking for the board on the network …")

    async def on_code(code, device):
        print(f"\n  Code: {code}   ({device.name}, key {device.fingerprint})\n")
        a = await asyncio.to_thread(input, "Does the board show the same code? [y/N] ")
        return a.strip().lower() == "y"

    try:
        info = await host.pair(on_code=on_code, address=address)
        print(f"Paired with {info.name}; it let this bridge reach: {', '.join(info.granted) or 'nothing yet'}")
        print("If Hermes is not listed, open Settings → Connected devices on the board and allow Hermes.")
        return 0
    except PairError as e:
        print(f"Pairing failed: {e}")
        if not address:
            print("If the board is not found automatically, pass its address, for example:")
            print("    python3 hermes_bridge.py pair BOARD_IP:PORT")
            print("The Pair screen on the board shows its address.")
        return 1
    finally:
        await host.close()


async def status() -> int:
    host = await open_host()
    devices = host.devices()
    if not devices:
        print("No paired boards.")
    for d in devices:
        print(f"{d.name}  id={d.id}  allowed: {', '.join(d.granted) or 'nothing'}")
    return 0


async def serve() -> None:
    host = await open_host()
    try:
        await Bridge(host).run()
    finally:
        await host.close()


def main() -> int:
    logging.basicConfig(level=logging.INFO, format="%(asctime)s %(levelname)s %(message)s")
    args = sys.argv[1:]
    if args and args[0] == "pair":
        return asyncio.run(pair(args[1] if len(args) > 1 else None))
    if args and args[0] == "status":
        return asyncio.run(status())
    if args and args[0] in ("-h", "--help"):
        print(__doc__)
        return 0
    try:
        asyncio.run(serve())
    except KeyboardInterrupt:
        pass
    return 0


if __name__ == "__main__":
    sys.exit(main())
