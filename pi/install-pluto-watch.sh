#!/bin/bash
# Install: sudo bash ~/dab/install-pluto-watch.sh
# Remove:  sudo systemctl disable --now pluto-watch
set -e
cd "$(dirname "$0")"
apt-get install -y --no-install-recommends uhubctl
install -o root -g root -m 755 pluto-watch /usr/local/sbin/pluto-watch
install -o root -g root -m 644 pluto-watch.service /etc/systemd/system/pluto-watch.service
systemctl daemon-reload
echo "== hub 1-1 as uhubctl sees it"
uhubctl -l 1-1 || echo "WARNING: uhubctl cannot control this hub"
echo "== USB chip firmware (needs 000137ad or newer)"
rpi-eeprom-update 2>/dev/null | grep -A3 -i vl805 || true
systemctl enable --now pluto-watch
sleep 4
systemctl --no-pager --lines=3 status pluto-watch
