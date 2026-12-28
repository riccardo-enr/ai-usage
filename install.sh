#!/bin/sh
# Installs or updates AI Usage from the latest main branch:
#   curl -fsSL https://raw.githubusercontent.com/riccardo-enr/ai-usage/main/install.sh | sh
# AI_USAGE_PREFIX changes the destination (default ~/.local).
set -eu

SOURCE_URL=https://github.com/riccardo-enr/ai-usage/archive/refs/heads/main.tar.gz

fail() {
  echo "ai-usage: $*" >&2
  exit 1
}

check_requirements() {
  missing=
  for tool in curl tar cc cmake pkg-config; do
    command -v "$tool" >/dev/null 2>&1 || missing="$missing $tool"
  done
  command -v ninja >/dev/null 2>&1 || command -v make >/dev/null 2>&1 || missing="$missing make"
  if command -v pkg-config >/dev/null 2>&1; then
    for library in sqlite3 yaml-0.1 libcurl ncursesw gtk4 libadwaita-1; do
      pkg-config --exists "$library" || missing="$missing $library"
    done
  fi
  [ -z "$missing" ] && return
  echo "ai-usage: missing build requirements:$missing" >&2
  echo "On Debian or Ubuntu:" >&2
  echo "  sudo apt install build-essential cmake pkg-config curl libsqlite3-dev libyaml-dev \\" >&2
  echo "    libcurl4-openssl-dev libncurses-dev libgtk-4-dev libadwaita-1-dev" >&2
  exit 1
}

main() {
  prefix=${AI_USAGE_PREFIX:-$HOME/.local}
  check_requirements
  work=$(mktemp -d)
  trap 'rm -rf "$work"' EXIT
  trap 'exit 1' HUP INT TERM

  echo "Downloading ai-usage..."
  curl -fsSL -o "$work/source.tar.gz" "$SOURCE_URL" || fail "download failed"
  mkdir "$work/source"
  tar -xzf "$work/source.tar.gz" -C "$work/source" --strip-components=1

  echo "Building..."
  generator="Unix Makefiles"
  command -v ninja >/dev/null 2>&1 && generator=Ninja
  {
    cmake -S "$work/source" -B "$work/build" -G "$generator" -DCMAKE_BUILD_TYPE=Release &&
      cmake --build "$work/build" --parallel 4 --target ai-usage ai-usage-tui ai-usage-gtk
  } >"$work/log" 2>&1 || {
    tail -n 40 "$work/log" >&2
    fail "build failed; the installed version was not changed"
  }

  cmake --install "$work/build" --prefix "$prefix" >"$work/log" 2>&1 || {
    tail -n 40 "$work/log" >&2
    fail "install failed"
  }
  # Picks up changed timer units; fails harmlessly without a systemd user session.
  systemctl --user daemon-reload >/dev/null 2>&1 || true

  echo "Installed ai-usage, ai-usage-tui and ai-usage-gtk in $prefix/bin. Restart any open dashboard."
  case ":$PATH:" in
    *":$prefix/bin:"*) ;;
    *) echo "Add $prefix/bin to your PATH to run them by name." ;;
  esac
  if ! systemctl --user is-enabled ai-usage-quota.timer >/dev/null 2>&1; then
    echo "Optional, keeps the Antigravity quota ready (runs agy every 4 minutes):"
    echo "  systemctl --user enable --now ai-usage-quota.timer"
  fi
}

# Called on the last line, so a partial download runs nothing.
main
