# tinyasr-ptt

Minimal C99 push-to-talk voice dictation daemon for Wayland (`dwl`, Sway, Hyprland, etc.) backed by [tinyasr](https://github.com/dkaraush/tinyasr).

Hold `Super_L`, speak, and release — the daemon captures mono 16 kHz audio from PipeWire, auto-detects the spoken language (`en`/`ru` via `tinylid`), transcribes locally on CPU, normalizes the output to lowercase without punctuation (keeping dashes and apostrophes), and types the whole phrase at once via `wtype`.

## Features

- **Pure C99 daemon:** Strict `-std=c99 -pedantic -Wall -Wextra` wrapper statically linked against `libtinyasr.a` with zero Python or Electron runtime overhead.
- **True hold-to-talk on `dwl`:** Reads `KEY_LEFTMETA` press and release events directly from `/dev/input/event*` via `poll(2)` (ignoring presses while `Ctrl` is held so `Ctrl+Super` still works cleanly).
- **Warm in RAM (~66 MB RSS):** Loads the quantized INT4 ASR model, Silero VAD, and `tinylid` once at startup for low-latency transcription.
- **Auto EN/RU language detection:** Uses `tinylid` with Silero VAD to select the spoken language per utterance before transcription (configurable via `-l`).
- **Zero-latency pre-roll capture:** Keeps a `pw-record --raw --format=f32 --rate=16000 --channels=1 --latency 20ms` stream open with a 400 ms ring buffer so the start of the first word is never clipped on `Super_L` press.
- **UTF-8 text normalization:** Lowercases ASCII and Cyrillic (`A-Z`, `А-Я`, `Ё`), strips ASCII and common Unicode punctuation, and collapses extra spaces before typing.
- **Paste all at once:** Emits the full utterance in one `wtype` call so apps receive a clean chunk with single-step undo.

## Files

- `tinyasr_ptt.c`: Event loop, `evdev` keyboard discovery, `pw-record` capture, `tinylid`/`tinyasr` inference, UTF-8 normalization, and `wtype` output.
- `Makefile`: Builds and installs `tinyasr-ptt` against a built `tinyasr` checkout.
- `tinyasr-ptt.service`: Example `systemd` user unit.

## Requirements

- Linux with `/dev/input/event*` access (user in the `input` group)
- PipeWire (`pw-record`)
- `wtype`
- Rust toolchain (`cargo`) to build `libtinyasr.a`
- `tinyasr` models in `~/.local/share/tinyasr/`:
  - `en-ru-uk.tzf`
  - `silero_vad.onnx`
  - `tinylid.bin`

## Installation

Build `tinyasr` with the C API (sparse checkout avoids cloning unused language models):

```sh
git clone --depth 1 --filter=blob:none --sparse https://github.com/dkaraush/tinyasr.git ~/.local/src/tinyasr
git -C ~/.local/src/tinyasr sparse-checkout set include src
cd ~/.local/src/tinyasr && cargo build --release --features c-api
```

Download the EN/RU/UK model, Silero VAD, and `tinylid`:

```sh
mkdir -p ~/.local/share/tinyasr
curl -fsSL https://github.com/dkaraush/tinyasr/raw/main/models/en-ru-uk.tzf.gz | gzip -d > ~/.local/share/tinyasr/en-ru-uk.tzf
curl -fsSL https://github.com/dkaraush/tinyasr/raw/main/models/silero_vad.onnx.gz | gzip -d > ~/.local/share/tinyasr/silero_vad.onnx
curl -fsSL https://github.com/dkaraush/tinyasr/raw/main/models/tinylid.bin.gz | gzip -d > ~/.local/share/tinyasr/tinylid.bin
```

Build and install `tinyasr-ptt`:

```sh
git clone https://github.com/y9felix/tinyasr-ptt.git ~/.local/src/tinyasr-ptt
make -C ~/.local/src/tinyasr-ptt install
```

Pass `TINYASR_DIR=/path/to/tinyasr` if `tinyasr` is not located at `../tinyasr`.

## Usage

```sh
tinyasr-ptt [-v] [-l langs] [-m model] [-s source] [-d vad] [-i lid]
```

| Flag | Default | Description |
| --- | --- | --- |
| `-v` | off | Log recording state, detected language, and normalized text to `stderr` |
| `-l` | `en,ru` | Comma-separated candidate languages for `tinylid` |
| `-m` | `~/.local/share/tinyasr/en-ru-uk.tzf` | Path to `.tzf` ASR model |
| `-s` | `mic-eq-source` | PipeWire capture target passed to `pw-record --target` |
| `-d` | `~/.local/share/tinyasr/silero_vad.onnx` | Path to Silero VAD model |
| `-i` | `~/.local/share/tinyasr/tinylid.bin` | Path to `tinylid` model |

## Systemd User Service

```sh
install -Dm644 tinyasr-ptt.service ~/.config/systemd/user/tinyasr-ptt.service
systemctl --user daemon-reload
systemctl --user enable --now tinyasr-ptt.service
```

## License

MIT License.
