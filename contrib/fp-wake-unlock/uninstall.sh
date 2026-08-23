#!/bin/sh
# Remove everything install.sh added. Run as root.
set -e

if [ "$(id -u)" -ne 0 ]; then
  echo "uninstall.sh must run as root" >&2
  exit 1
fi

systemctl disable --now fp-unlock.service 2>/dev/null || true
rm -f /etc/systemd/system/fp-unlock.service \
      /usr/lib/systemd/system-sleep/90-fp-wake-arm \
      /usr/local/libexec/fp-wake-arm \
      /usr/local/libexec/fp-unlock \
      /usr/local/bin/fp-lock-suspend \
      /usr/local/bin/fp-wake-test
rm -rf /usr/local/share/doc/fp-wake-unlock
systemctl daemon-reload

echo "Removed. Run setup-keybinding.sh --revert as your user to restore Super+L."
rm -rf /run/fp-unlock
