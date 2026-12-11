#!/bin/bash
set -eu

source_dir=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)
base=/opt/wt32-wol
host=${1:?Usage: sudo bash server/deploy.sh wake.example.com}
if [[ ! $host =~ ^[a-zA-Z0-9][a-zA-Z0-9.-]*[a-zA-Z0-9]$ ]] || [[ $host != *.* ]]; then
    echo "Provide the HTTPS domain name." >&2
    exit 1
fi

install -d -m 0755 "$base" "$base/broker"
install -d -m 0700 "$base/secrets"
install -m 0644 "$source_dir/gateway.py" "$base/gateway.py"
install -m 0644 "$source_dir/mosquitto.conf" "$source_dir/acl" "$base/broker/"
printf 'WAKE_HOST=%s\n' "$host" > "$base/wake.env"

umask 077
for purpose in board mqtt http; do
    test -s "$base/secrets/$purpose-password" ||
        openssl rand -hex 24 > "$base/secrets/$purpose-password"
done

if [ ! -s "$base/secrets/passwords" ]; then
    password_file=$(mktemp "$base/secrets/passwords.XXXXXX")
    /usr/bin/mosquitto_passwd -b -c "$password_file" wake-board \
        "$(cat "$base/secrets/board-password")"
    /usr/bin/mosquitto_passwd -b "$password_file" wake-web \
        "$(cat "$base/secrets/mqtt-password")"
    mv "$password_file" "$base/secrets/passwords"
fi

install -m 0644 "$source_dir/mqtt.service" /etc/systemd/system/wt32-mqtt.service
install -m 0644 "$source_dir/wake.service" /etc/systemd/system/wt32-wake.service
systemctl daemon-reload
systemctl enable --now wt32-mqtt.service
systemctl enable --now wt32-wake.service
systemctl restart wt32-mqtt.service wt32-wake.service

for attempt in {1..15}; do
    http=$(curl -s --max-time 1 -o /dev/null -w '%{http_code}' http://127.0.0.1:19003/wake || true)
    if [ "$http" = 401 ] && systemctl is-active --quiet wt32-mqtt.service; then
        break
    fi
    sleep 1
done
test "$http" = 401
systemctl is-active --quiet wt32-mqtt.service

echo "Services ready. Configure the HTTPS virtual host using server/nginx.conf."
