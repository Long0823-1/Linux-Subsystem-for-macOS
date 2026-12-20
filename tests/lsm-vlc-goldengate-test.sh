#!/bin/sh
# Check the prepared VLC bundle without using an audio output device.
set -eu
if [ "$#" -ne 1 ] || [ "$(id -u)" -eq 0 ]; then
  echo "Usage: run as the logged-in user: $0 /path/to/VLC.app" >&2
  exit 2
fi
app=$(CDPATH= cd "$1" && pwd -P)
script_dir=$(CDPATH= cd "$(dirname "$0")" && pwd -P)
checker="$script_dir/lsm-arm64-runtime-check.py"
python=/usr/local/lib/lsm/hao-embed/python/bin/python3
main="$app/Contents/MacOS/VLC"
if [ ! -x "$main" ] || [ ! -r "$checker" ] || [ ! -x "$python" ]; then
  echo "VLC, runtime checker or guest Python is missing." >&2
  exit 1
fi
/usr/bin/codesign --verify --deep --strict --arch x86_64 "$app"
umask 077
tmp=$(mktemp -d "${TMPDIR:-/tmp}/lsm-vlc.XXXXXX")
trap 'rm -rf "$tmp"' EXIT
trap 'exit 1' HUP INT TERM
/usr/bin/env -i PATH=/usr/bin:/bin HOME="$tmp" "$python" - "$tmp/input.wav" <<'PY'
import math, struct, sys, wave
with wave.open(sys.argv[1], "wb") as out:
    out.setparams((1, 2, 44100, 0, "NONE", "not compressed"))
    out.writeframes(b"".join(struct.pack("<h", int(8000 * math.sin(2 * math.pi * 440 * i / 44100)))
                             for i in range(44100)))
PY
run_checked() {
  # Known remaining unresolved imports with the export-trie empty-edge
  # libhao (2026-12-20, VLC 3.0.24): 359, all __objc_empty_vtable
  # (358) plus _OBJC_CLASS_$_SUUpdater (1, Sparkle not loaded). The
  # export-trie symbols are gone (596 -> 359); any increase fails.
  /usr/bin/env -i PATH=/usr/bin:/bin HOME="$tmp" TMPDIR="$tmp" \
    "$python" "$checker" --timeout 90 --max-unresolved 359 -- "$@"
}
status=0
echo "VLC version check"
run_checked "$main" --version || status=1
echo "VLC synthetic WAV transcode check"
# No --no-one-instance: that option comes from the macosx interface
# plugin, which does not load while Sparkle is refused (legacy dyld);
# the dummy interface in an isolated HOME does not need it.
run_checked "$main" --intf dummy --no-video --play-and-exit \
  "$tmp/input.wav" "--sout=#transcode{acodec=s16l,channels=1,samplerate=44100}:std{access=file,mux=wav,dst=$tmp/output.wav}" \
  || status=1
if ! /usr/bin/env -i PATH=/usr/bin:/bin HOME="$tmp" "$python" - "$tmp/output.wav" <<'PY'
import sys, wave
try:
    with wave.open(sys.argv[1], "rb") as audio:
        assert audio.getnchannels() == 1 and audio.getframerate() == 44100
        assert audio.getnframes() > 0 and any(audio.readframes(audio.getnframes()))
except (OSError, EOFError, wave.Error, AssertionError):
    sys.exit(1)
PY
then
  echo "VLC did not produce a valid nonempty WAV." >&2
  status=1
fi
exit "$status"
