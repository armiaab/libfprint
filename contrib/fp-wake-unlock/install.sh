#!/bin/sh
# Install the wake-and-unlock helpers. Run as root.
#
#   sudo ./install.sh
#
# Then run ./setup-keybinding.sh as your normal user to rebind Super+L.
set -e

if [ "$(id -u)" -ne 0 ]; then
  echo "install.sh must run as root" >&2
  exit 1
fi

here=$(cd "$(dirname "$0")" && pwd)

# fp-unlock is C so that an always-resident daemon costs kilobytes rather than
# the ~30 MB a Python one does. Needs gcc and glib2-devel / libglib2.0-dev,
# which building libfprint already requires.
make -C "$here" >/dev/null

install -Dm755 "$here/fp-wake-arm"      /usr/local/libexec/fp-wake-arm
install -Dm755 "$here/fp-unlock"        /usr/local/libexec/fp-unlock
install -Dm755 "$here/fp-lock-suspend"  /usr/local/bin/fp-lock-suspend
install -Dm755 "$here/fp-wake-test"     /usr/local/bin/fp-wake-test
install -Dm755 "$here/90-fp-wake-arm"   /usr/lib/systemd/system-sleep/90-fp-wake-arm
install -Dm644 "$here/fp-unlock.service" /etc/systemd/system/fp-unlock.service
install -Dm644 "$here/README.md"        /usr/local/share/doc/fp-wake-unlock/README.md

restorecon -R /usr/local/libexec /usr/local/bin /usr/lib/systemd/system-sleep /etc/systemd/system 2>/dev/null || true

systemctl daemon-reload
systemctl enable --now fp-unlock.service

echo
echo "Installed. Now, as your normal user (not root):"
echo "    $here/setup-keybinding.sh"
