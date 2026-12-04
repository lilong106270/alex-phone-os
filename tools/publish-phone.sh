#!/bin/sh
# publish-phone.sh - publish the Alex Phone OS store backend to
# the spare host (P6-S4, host half).
#
# Rebuilds the signed repo (examples/repo: INDEX.TXT + *.apkg)
# from every app directory under examples/ with tools/apkg_phone.py,
# pushes the files to alexos-host:~/phone-store/ over the direct
# SSH channel, ensures the phone-store systemd unit (python3
# http.server on :8124, directory ~/phone-store) is installed and
# active, and proves the result with on-host curl + sha256 checks.
#
# Layout on the host (mirrors the desktop store's shape):
#   http://192.168.101.18:8124/INDEX.TXT
#   http://192.168.101.18:8124/packages/<name>.apkg
#
# Guest-side fetching waits for the network transplant
# (virtio-net + TCP/IP); see PARALLEL-PLAN.md P6-S4. Idempotent:
# re-running republishes the current repo snapshot.
set -e
cd "$(dirname "$0")/.."

SSH_HOST="lilong@lilong106270.xin"

echo "== build signed repo =="
for app in examples/*/; do
    [ -f "$app/MANIFEST.TXT" ] || continue
    python3 tools/apkg_phone.py pack "$app" --repo examples/repo \
        --sign tools/publisher_ed25519.pem
done

echo "== push to alexos-host =="
TMP=$(mktemp -d)
trap 'rm -rf "$TMP"' EXIT
{
    echo 'set -e'
    echo 'mkdir -p ~/phone-store/packages'
    echo "base64 -d > ~/phone-store/INDEX.TXT <<'B64EOF'"
    base64 examples/repo/INDEX.TXT
    echo 'B64EOF'
    for pkg in examples/repo/*.apkg; do
        name=$(basename "$pkg")
        echo "base64 -d > ~/phone-store/packages/$name <<'B64EOF'"
        base64 "$pkg"
        echo 'B64EOF'
    done
    cat <<'UNITEOF'
cat > /tmp/phone-store.service <<'EOF'
[Unit]
Description=Alex Phone OS store backend (static .apkg repo)
After=network.target

[Service]
ExecStart=/usr/bin/python3 -m http.server 8124 --directory /home/lilong/phone-store
Restart=on-failure
User=lilong

[Install]
WantedBy=multi-user.target
EOF
sudo cp /tmp/phone-store.service /etc/systemd/system/phone-store.service
sudo systemctl daemon-reload
sudo systemctl enable --now phone-store.service
sleep 1
echo "--- service: $(systemctl is-active phone-store.service) ---"
echo "--- INDEX.TXT via HTTP ---"
curl -s http://127.0.0.1:8124/INDEX.TXT
echo "--- package sha256: HTTP vs on-disk ---"
for p in ~/phone-store/packages/*.apkg; do
  n=$(basename "$p")
  echo "--- $n ---"
  curl -s "http://127.0.0.1:8124/packages/$n" | sha256sum
  sha256sum "$p"
done
UNITEOF
} > "$TMP/remote.sh"
ssh -p 18822 -i "$HOME/.ssh/id_ed25519" -o IdentitiesOnly=yes \
    -o UserKnownHostsFile="$HOME/.ssh/known_hosts_direct" \
    -o ConnectTimeout=90 \
    -o "ProxyCommand=python3 $HOME/workspace/gen-ssh-proxy.py %h %p" \
    "$SSH_HOST" 'bash -s' < "$TMP/remote.sh"
echo "== publish done =="
