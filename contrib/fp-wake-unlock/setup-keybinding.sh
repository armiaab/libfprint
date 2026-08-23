#!/bin/sh
# Point Super+L at fp-lock-suspend instead of GNOME's plain screen lock.
# Run as your normal desktop user, NOT as root.
#
#   ./setup-keybinding.sh           bind it
#   ./setup-keybinding.sh --revert  put GNOME's lock screen back
set -e

MEDIA=org.gnome.settings-daemon.plugins.media-keys
ROOT=/org/gnome/settings-daemon/plugins/media-keys/custom-keybindings
SCHEMA=org.gnome.settings-daemon.plugins.media-keys.custom-keybinding
NAME='Lock and suspend'

if [ "$(id -u)" -eq 0 ]; then
  echo "run this as your desktop user, not root" >&2
  exit 1
fi

list=$(gsettings get $MEDIA custom-keybindings)

# Find an existing slot of ours, or the first free custom slot.
slot=
for i in 0 1 2 3 4 5 6 7 8 9; do
  path="$ROOT/custom$i/"
  case "$list" in
    *"'$path'"*)
      if [ "$(gsettings get "$SCHEMA:$path" name)" = "'$NAME'" ]; then
        slot=$path
        break
      fi
      ;;
    *)
      [ -z "$slot" ] && slot=$path
      ;;
  esac
done

if [ "$1" = "--revert" ]; then
  gsettings set $MEDIA screensaver "['<Super>l']"
  case "$list" in
    *"'$slot'"*)
      new=$(printf '%s' "$list" | sed "s|'$slot', *||; s|, *'$slot'||; s|'$slot'||")
      gsettings set $MEDIA custom-keybindings "$new"
      ;;
  esac
  echo "Super+L restored to GNOME's lock screen."
  exit 0
fi

# GNOME's own screensaver binding has to let go of Super+L first, or the two
# grabs fight and the custom one never fires.
gsettings set $MEDIA screensaver "[]"

gsettings set "$SCHEMA:$slot" name "$NAME"
gsettings set "$SCHEMA:$slot" command '/usr/local/bin/fp-lock-suspend'
gsettings set "$SCHEMA:$slot" binding '<Super>l'

case "$list" in
  *"'$slot'"*) ;;
  "@as []"|"[]") gsettings set $MEDIA custom-keybindings "['$slot']" ;;
  *) gsettings set $MEDIA custom-keybindings "$(printf '%s' "$list" | sed "s|]$|, '$slot']|")" ;;
esac

echo "Super+L now locks and suspends."
