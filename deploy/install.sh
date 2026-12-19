#!/bin/bash
# Install or update walkie-relay on the server. Safe to run again.
#   sudo deploy/install.sh            deploy the checkout's HEAD
#   sudo deploy/install.sh v0.2.0     deploy a tag or commit
#
# Everything installed comes from that commit, never from uncommitted files:
#   - system user walkie-relay; code in /opt/walkie-relay/app, venv in /opt/walkie-relay/venv
#   - device list in /etc/walkie-relay/devices.json, created empty on the first run
#   - walkie-relay.service on 127.0.0.1:8002 and an nginx site on 127.0.0.1:8097
#   - /usr/local/bin/walkie-devices, which manages the device list
#   - /usr/local/bin/walkie-admin-access, which turns on the admin page (/admin) behind Cloudflare Access,
#     and walkie-relay-jwks.timer, which fetches Access's signing keys for it every hour
# It does NOT touch Cloudflare. Point the tunnel's public hostname at http://127.0.0.1:8097 with no Access
# login in front of it: the walkies can't log in, and their tokens are the gate.
set -euo pipefail
[ "$(id -u)" = 0 ] || { echo "run with sudo"; exit 1; }
SRC="$(cd "$(dirname "$0")/.." && pwd)"
OWNER="${SUDO_USER:-$(stat -c %U "$SRC")}"
SVC=walkie-relay
git_src() { sudo -u "$OWNER" git -C "$SRC" "$@"; }
COMMIT="$(git_src rev-parse --verify "${1:-HEAD}^{commit}")"
SHORT="$(git_src rev-parse --short "$COMMIT")"

echo "== 1/6 user and folders"
id "$SVC" >/dev/null 2>&1 || useradd --system --no-create-home --home-dir /nonexistent --shell /usr/sbin/nologin "$SVC"
install -d -m 0755 /opt/$SVC
install -d -m 0750 -o root -g "$SVC" /etc/$SVC

echo "== 2/6 code ($SHORT)"
STAGE="$(mktemp -d)"
trap 'rm -rf "$STAGE"' EXIT
git_src archive "$COMMIT" server deploy | tar -x -C "$STAGE"
rm -rf /opt/$SVC/app.new
cp -r "$STAGE/server" /opt/$SVC/app.new
chown -R root:root /opt/$SVC/app.new
chmod -R u=rwX,go=rX /opt/$SVC/app.new

echo "== 3/6 python environment"
[ -x /opt/$SVC/venv/bin/python ] || python3 -m venv /opt/$SVC/venv
/opt/$SVC/venv/bin/pip install -q --upgrade pip
/opt/$SVC/venv/bin/pip install -q -r /opt/$SVC/app.new/requirements.txt
rm -rf /opt/$SVC/app.old
if [ -d /opt/$SVC/app ]; then mv /opt/$SVC/app /opt/$SVC/app.old; fi
mv /opt/$SVC/app.new /opt/$SVC/app
echo "$SHORT" > /opt/$SVC/COMMIT

echo "== 4/6 device list"
if [ ! -f /etc/$SVC/devices.json ]; then
    echo '{"devices": []}' > /etc/$SVC/devices.json
    echo "   created an empty /etc/$SVC/devices.json"
else
    echo "   keeping the existing /etc/$SVC/devices.json"
fi
for f in /etc/$SVC/devices.json /etc/$SVC/$SVC.env; do
    if [ -f "$f" ]; then chown root:"$SVC" "$f"; chmod 640 "$f"; fi
done
install -m 0755 "$STAGE/deploy/walkie-devices" "$STAGE/deploy/walkie-admin-access" /usr/local/bin/
install -m 0755 "$STAGE/deploy/walkie-fetch-jwks" /opt/$SVC/walkie-fetch-jwks

echo "== 5/6 unit"
install -m 0644 "$STAGE/deploy/$SVC.service" "$STAGE/deploy/$SVC-jwks.service" "$STAGE/deploy/$SVC-jwks.timer" /etc/systemd/system/
systemctl daemon-reload
systemctl enable -q $SVC.service $SVC-jwks.timer
systemctl start $SVC-jwks.timer
# Creates /var/lib/walkie-relay and, once the admin page is set up, refreshes the keys before the relay starts.
systemctl start $SVC-jwks.service || echo "   WARN: could not fetch the Access signing keys (journalctl -u $SVC-jwks); the admin page stays closed until this works"
systemctl restart $SVC.service

echo "== 6/6 nginx"
install -m 0644 "$STAGE/deploy/nginx-$SVC-admin.inc" /etc/nginx/$SVC-admin.inc
install -m 0644 "$STAGE/deploy/nginx-$SVC.conf" /etc/nginx/sites-available/$SVC
ln -sf /etc/nginx/sites-available/$SVC /etc/nginx/sites-enabled/$SVC
nginx -t
systemctl reload nginx

echo "== result"
ok=""
for _ in 1 2 3 4 5 6 7 8 9 10; do
    if out="$(curl -fsS -m 3 http://127.0.0.1:8097/healthz 2>/dev/null)"; then ok=1; break; fi
    sleep 1
done
systemctl is-active $SVC.service || true
if [ -z "$ok" ]; then
    echo "FAILED: /healthz does not answer through nginx. See: journalctl -u $SVC -n 50"
    exit 1
fi
echo "$out"
echo "Commit $SHORT is live on 127.0.0.1:8097."
echo "Add a walkie:  sudo walkie-devices add salt-1 --name \"Caleb\"   (prints its token once)"
echo "Cloudflare:    tunnel hostname -> http://127.0.0.1:8097, with no Access login on / , /ws or /healthz"
if grep -qs '^WALKIE_ACCESS_AUD=.' /etc/$SVC/$SVC.env; then
    echo "Admin page:    on; /admin without a login answers HTTP $(curl -s -o /dev/null -m 5 -w '%{http_code}' http://127.0.0.1:8097/admin) (403 expected)"
else
    echo "Admin page:    off. Make an Access application for <hostname>/admin, then: sudo walkie-admin-access <team>.cloudflareaccess.com <AUD>"
fi
