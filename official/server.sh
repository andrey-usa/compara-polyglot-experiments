#!/usr/bin/env bash
# The evaluation on a rented Hetzner server, from its rescue system to the table, without another hand:
#   curl -fsSL https://raw.githubusercontent.com/andrey-usa/compara-polyglot-experiments/COMMIT/official/server.sh | bash -s COMMIT
# It ERASES the first drive, installs Ubuntu 24.04 there and restarts. The new system evaluates at its first start, and shows how far it is
# and then the table on http://ADDRESS/ . About one and a half hours. The password or key stays that of the rescue system.
set -euo pipefail
COMMIT=${1:?the commit to evaluate}
[ -d /root/images ] || [ -d /root/.oldroot ] || { echo "This is not Hetzner's rescue system; nothing was done."; exit 1; }
install=$(command -v installimage || echo /root/.oldroot/nfs/install/installimage)
[ -x "$install" ] || { echo "no installimage here; nothing was done"; exit 1; }
lscpu | grep 'Model name'
lscpu | grep -q 'EPYC 7502P' || { echo "This is not the contest's processor; nothing was done."; exit 1; }
drive=$(lsblk -dnpo NAME,TYPE | awk '$2 == "disk" { print $1; exit }')
image=$(ls /root/images/Ubuntu-2404-noble-amd64-base.tar.* /root/.oldroot/nfs/images/Ubuntu-2404-noble-amd64-base.tar.* 2>/dev/null | grep -v '\.sig$' | head -1)
[ -n "$drive" ] && [ -n "$image" ] || { echo "no drive or no image; nothing was done"; exit 1; }
{
  echo "DRIVE1 $drive"; echo "SWRAID 0"; echo "BOOTLOADER grub"; echo "HOSTNAME onebrc"
  [ -d /sys/firmware/efi ] && echo "PART /boot/efi esp 256M"
  echo "PART /boot ext4 1G"; echo "PART / ext4 all"; echo "IMAGE $image"
  [ -s /root/.ssh/authorized_keys ] && echo "SSHKEYS_URL /root/.ssh/authorized_keys"
} > /tmp/setup.conf

# runs in the new system before its first start
cat > /tmp/after.sh <<AFTER
#!/bin/bash
cat > /root/evaluate.sh <<'EOF'
#!/bin/bash
export HOME=/root DEBIAN_FRONTEND=noninteractive LC_ALL=C.UTF-8
mkdir -p /root/page /root/1brc
page() { while :; do {
    echo "$COMMIT"; date -u
    for f in table.txt machine.txt build.txt; do [ -s /root/1brc/out/\$f ] && { echo; echo "== \$f"; cat /root/1brc/out/\$f; }; done
    echo; echo "== log"; tail -n 40 /root/run.log
  } > /root/page/new 2>/dev/null; mv /root/page/new /root/page/index.txt
  { echo '<!doctype html><meta charset=utf-8><meta http-equiv=refresh content=60><pre>'; sed 's/&/\&amp;/g;s/</\&lt;/g' /root/page/index.txt; } > /root/page/index.html
  sleep 30; done; }
# on processors that the evaluation doesn't use
taskset -pc 16-31 \$\$ > /dev/null; page & python3 -m http.server 80 -d /root/page > /dev/null 2>&1 &
taskset -pc 0-31 \$\$ > /dev/null
apt-get -qq update; apt-get -qq install -y curl ca-certificates
curl -fsSL --retry 9 --retry-all-errors https://codeload.github.com/andrey-usa/compara-polyglot-experiments/tar.gz/$COMMIT | tar xz -C /root/1brc --strip-components=1
cd /root/1brc && { [ -f out/done ] || official/run.sh; }; echo "ended with \$?"
tar czf /root/page/out.tgz -C /root/1brc out
wait
EOF
chmod +x /root/evaluate.sh
cat > /etc/systemd/system/evaluate.service <<'EOF'
[Unit]
After=network-online.target
Wants=network-online.target
[Service]
ExecStart=/root/evaluate.sh
StandardOutput=append:/root/run.log
StandardError=inherit
[Install]
WantedBy=multi-user.target
EOF
systemctl enable evaluate.service
AFTER
chmod +x /tmp/after.sh
cat /tmp/setup.conf
"$install" -a -c /tmp/setup.conf -x /tmp/after.sh
address=$(ip -4 route get 1.1.1.1 | sed -n 's/.*src \([0-9.]*\).*/\1/p')
echo; echo "Installed. It restarts now; from about five minutes on, look at http://$address/"
sleep 5; reboot
