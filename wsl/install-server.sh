#!/bin/bash
# Installs `bosun run`, `status` and `config` for this user on a Linux machine with no Windows side, such as a server.
# Safe while jobs run: each file is replaced whole, and the slots are locks that the old and the new version share.
# usage: install-server.sh [slots]
set -eu
if command -v cmd.exe >/dev/null || [ -n "${WSL_DISTRO_NAME:-}" ]; then
  echo "install-server.sh: this is WSL, whose jobs share the Windows queue: use pwsh scripts/install.ps1" >&2
  exit 1
fi
here="$(cd "$(dirname "$0")" && pwd)"
share="$HOME/.local/share/bosun"
mkdir -p "$HOME/.local/bin" "$HOME/.config/bosun" "$share"
put() { install -m 755 "$1" "$2.new" && mv -f "$2.new" "$2"; }
put "$here/slots.py" "$share/slots.py"
put "$here/away.py" "$share/away.py"
put "$here/suite.py" "$share/suite.py"
put "$here/enable-write-budget.sh" "$share/enable-write-budget.sh"
# Every other line of this file is the owner's own, such as the machines `bosun away` and `bosun suite` use, and stays.
away="$(grep -v '^BOSUN_EXE=' "$HOME/.config/bosun/env" 2>/dev/null || true)"
printf 'BOSUN_EXE=%q\n%s' "$share/slots.py" "${away:+$away$'\n'}" > "$HOME/.config/bosun/env.new"
mv -f "$HOME/.config/bosun/env.new" "$HOME/.config/bosun/env"
[ $# -eq 0 ] || "$share/slots.py" config set slots "$1"
put "$here/bosun" "$HOME/.local/bin/bosun"
"$HOME/.local/bin/bosun" status
case ":$PATH:" in
  *":$HOME/.local/bin:"*) ;;
  *) echo "note: $HOME/.local/bin is not on PATH in this shell" ;;
esac
