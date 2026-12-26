#!/usr/bin/env bash
set -euo pipefail

if [[ $# -lt 1 ]]; then
  echo "Usage: $0 <path-to-app.ipa> [--restart-sb]"
  exit 2
fi

IPA="$1"
RESTART_SB="${2:-}"
if [[ ! -f "$IPA" ]]; then
  echo "Error: file not found: $IPA"
  exit 1
fi

SSH_KEY="/home/baykedy/.ssh/id_ed25519"
KNOWN_HOSTS="/home/baykedy/temp/ios/build/known_hosts"
HOST=""

for candidate in 192.168.7.2 192.168.1.20; do
  if ssh -i "$SSH_KEY" -o StrictHostKeyChecking=no -o UserKnownHostsFile="$KNOWN_HOSTS" -o ConnectTimeout=3 "root@${candidate}" "true" 2>/dev/null; then
    HOST="$candidate"
    break
  fi
done

if [[ -z "$HOST" ]]; then
  echo "Error: phone unreachable over USB (192.168.7.2) or Wi-Fi (192.168.1.20)"
  exit 1
fi
echo "Connected via root@${HOST}"

WORK="$(mktemp -d /tmp/ipa_install.XXXXXX)"
trap 'rm -rf "$WORK"' EXIT

echo "Extracting $(basename "$IPA")..."
unzip -q "$IPA" -d "$WORK"

APP_PATH="$(find "$WORK/Payload" -maxdepth 1 -name '*.app' -type d | head -n 1)"
if [[ -z "$APP_PATH" ]]; then
  echo "Error: no .app bundle found inside Payload/"
  exit 1
fi

APP_NAME="$(basename "$APP_PATH")"
echo "Found bundle: $APP_NAME"

# Check encryption (cryptid) and ad-hoc sign all Mach-O binaries (main exec + Frameworks + dylibs)
python3 - "$APP_PATH" <<'PY'
import os, plistlib, struct, subprocess, sys

app_path = sys.argv[1]
sign_py = "/tmp/opencode/wifi-research/adhoc_sign.py"

def is_macho(p):
    try:
        with open(p, "rb") as f:
            hdr = f.read(32)
        if len(hdr) < 28:
            return False
        magic = struct.unpack_from("<I", hdr, 0)[0]
        return magic in (0xfeedfacf, 0xfeedface, 0xbebafeca, 0xcafebabe)
    except Exception:
        return False

def check_cryptid(p):
    try:
        with open(p, "rb") as f:
            b = f.read(16384)
        magic = struct.unpack_from("<I", b, 0)[0]
        if magic != 0xfeedfacf:
            return 0
        ncmds = struct.unpack_from("<I", b, 16)[0]
        off = 32
        for _ in range(ncmds):
            if off + 8 > len(b): break
            cmd, sz = struct.unpack_from("<II", b, off)
            if cmd in (0x21, 0x2c) and off + 20 <= len(b):
                _, _, cid = struct.unpack_from("<III", b, off + 8)
                return cid
            off += sz
    except Exception:
        pass
    return 0

with open(os.path.join(app_path, "Info.plist"), "rb") as f:
    info = plistlib.load(f)
main_exec = info.get("CFBundleExecutable", "")
if main_exec:
    mp = os.path.join(app_path, main_exec)
    if os.path.isfile(mp):
        cid = check_cryptid(mp)
        if cid != 0:
            print(f"WARNING: {main_exec} has FairPlay cryptid={cid} (encrypted App Store binary; may not launch!)")

signed = 0
for root, dirs, files in os.walk(app_path):
    for fn in files:
        full = os.path.join(root, fn)
        if os.path.islink(full) or not os.path.isfile(full):
            continue
        if is_macho(full):
            os.chmod(full, 0o755)
            if os.path.isfile(sign_py):
                r = subprocess.run(["python3", sign_py, full], capture_output=True, text=True)
                if r.returncode == 0:
                    signed += 1
print(f"Ad-hoc signed {signed} Mach-O binary/framework file(s).")
PY

echo "Copying $APP_NAME to root@${HOST}:/Applications/..."
tar -C "$WORK/Payload" -cf - "$APP_NAME" | \
  ssh -i "$SSH_KEY" -o StrictHostKeyChecking=no -o UserKnownHostsFile="$KNOWN_HOSTS" \
    "root@${HOST}" "rm -rf '/Applications/${APP_NAME}' && tar -C /Applications -xf - && chown -R root:wheel '/Applications/${APP_NAME}'"

echo "Registering in LaunchServices with dedicated data container..."
ssh -i "$SSH_KEY" -o StrictHostKeyChecking=no -o UserKnownHostsFile="$KNOWN_HOSTS" \
  "root@${HOST}" "/var/local/bin/sweet-appreg '/Applications/${APP_NAME}'"

if [[ "$RESTART_SB" == "--restart-sb" ]]; then
  echo "Restarting SpringBoard (keeping iconservicesagent untouched)..."
  ssh -i "$SSH_KEY" -o StrictHostKeyChecking=no -o UserKnownHostsFile="$KNOWN_HOSTS" \
    "root@${HOST}" 'for p in $(/bin/ps -A -o pid,comm | grep "SpringBoard.app/SpringBoard" | while read pid comm; do echo "$pid"; done); do kill -9 "$p" 2>/dev/null || true; done'
fi

echo "Done! $APP_NAME installed to /Applications/${APP_NAME}."
