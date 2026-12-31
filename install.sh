#!/usr/bin/env bash
#
# install.sh -- one-command installer for resolve-linux-patcher.
#
#   curl -fsSL https://github.com/Samuelzin-jgs/resolve-linux-patcher/releases/latest/download/install.sh | bash
#
# or, from an unpacked release tarball:   ./install.sh
#
# It downloads the latest release (checksum-verified), patches DaVinci Resolve,
# and -- unless you say no -- sets up a small systemd watcher that re-applies the
# patch by itself whenever a Resolve update replaces the patched binary.
#
# Options:
#   --uninstall        restore Resolve's original files and remove the watcher
#   --status           show what is installed
#   --yes, -y          do not ask anything (accept the defaults)
#   --no-auto          do not install the auto re-apply watcher
#   --version TAG      install this release instead of the latest (e.g. v0.2.0)
#   --root DIR         Resolve install root (default /opt/resolve)
#   --reapply          internal: what the watcher runs after an update
#
set -euo pipefail

REPO="Samuelzin-jgs/resolve-linux-patcher"
NAME="resolve-linux-patcher"
ROOT="${RESOLVE_ROOT:-/opt/resolve}"
ASSUME_YES=0
AUTO=ask
VERSION=""
MODE=install

# ------------------------------------------------------------------ messages
case "${LC_ALL:-${LC_MESSAGES:-${LANG:-}}}" in pt*) PT=1 ;; *) PT=0 ;; esac
t() { if [ "$PT" = 1 ]; then printf '%s' "$2"; else printf '%s' "$1"; fi; }

if [ -t 1 ]; then B=$'\033[1m'; G=$'\033[32m'; Y=$'\033[33m'; R=$'\033[31m'; N=$'\033[0m'
else B=""; G=""; Y=""; R=""; N=""; fi
step() { printf '\n%s==>%s %s\n' "$B" "$N" "$*"; }
ok()   { printf '  %s✓%s %s\n' "$G" "$N" "$*"; }
note() { printf '  %s\n' "$*"; }
warn() { printf '  %s!%s %s\n' "$Y" "$N" "$*" >&2; }
die()  { printf '\n%s✗ %s%s\n' "$R" "$*" "$N" >&2; exit 1; }

# Prompts read the terminal, so `curl ... | bash` can still ask.
TTY=/dev/tty
have_tty() { [ -r "$TTY" ] && [ -w "$TTY" ] && { : < "$TTY"; } 2>/dev/null; }
ask_yn() {                      # $1 = question, $2 = default (y|n)
    local ans def="$2"
    if [ "$ASSUME_YES" = 1 ] || ! have_tty; then [ "$def" = y ]; return; fi
    while :; do
        printf '  %s %s ' "$1" "$( [ "$def" = y ] && t '[Y/n]' '[S/n]' || t '[y/N]' '[s/N]')" > "$TTY"
        read -r ans < "$TTY" || ans=""
        ans="${ans:-$def}"
        case "$ans" in [YySs]*) return 0 ;; [Nn]*) return 1 ;; esac
    done
}

usage() { awk 'NR>=3 { if ($0 !~ /^#/) exit; sub(/^# ?/, ""); print }' "$0"; exit "${1:-0}"; }

while [ $# -gt 0 ]; do
    case "$1" in
        --uninstall) MODE=uninstall ;;
        --status)    MODE=status ;;
        --reapply)   MODE=reapply; ASSUME_YES=1 ;;
        -y|--yes)    ASSUME_YES=1 ;;
        --no-auto)   AUTO=no ;;
        --auto)      AUTO=yes ;;
        --version)   VERSION="${2:?--version needs a tag}"; shift ;;
        --root)      ROOT="${2:?--root needs a directory}"; shift ;;
        -h|--help)   usage 0 ;;
        *) die "$(t "unknown option: $1" "opção desconhecida: $1")" ;;
    esac
    shift
done
ROOT="${ROOT%/}"

# ------------------------------------------------------------------ layout
# Where the tool itself lives.  If Resolve is writable by this user, everything
# stays in the user's home and the watcher is a user unit.  If it needs root,
# the tool goes to /usr/local/lib (root-owned) and the watcher is a system unit:
# a root service must never run code from a user-writable directory.
if [ -w "$ROOT/bin/resolve" ] && [ -w "$ROOT/libs" ] && [ "$(id -u)" -ne 0 ]; then
    SCOPE=user
    PREFIX="${XDG_DATA_HOME:-$HOME/.local/share}/$NAME"
    UNIT_DIR="${XDG_CONFIG_HOME:-$HOME/.config}/systemd/user"
    SUDO=""
    SYSTEMCTL=(systemctl --user)
    WANTED=default.target
else
    SCOPE=system
    PREFIX="/usr/local/lib/$NAME"
    UNIT_DIR="/etc/systemd/system"
    if [ "$(id -u)" -eq 0 ]; then SUDO=""; else SUDO="sudo"; fi
    SYSTEMCTL=($SUDO systemctl)
    WANTED=multi-user.target
fi
CURRENT="$PREFIX/current"
UNIT="$NAME"

resolve_running() { pgrep -x resolve >/dev/null 2>&1 || pgrep -f "^$ROOT/bin/resolve" >/dev/null 2>&1; }

need() {
    local miss="" c
    for c in "$@"; do command -v "$c" >/dev/null 2>&1 || miss="$miss $c"; done
    [ -z "$miss" ] && return 0
    die "$(t "missing programs:$miss
  Install them with your package manager, e.g.
    Arch/CachyOS:   sudo pacman -S --needed python binutils curl
    Debian/Ubuntu:  sudo apt install python3 binutils curl
    Fedora/Rocky:   sudo dnf install python3 binutils curl" \
"programas que faltam:$miss
  Instale com o gerenciador de pacotes, por exemplo:
    Arch/CachyOS:   sudo pacman -S --needed python binutils curl
    Debian/Ubuntu:  sudo apt install python3 binutils curl
    Fedora/Rocky:   sudo dnf install python3 binutils curl")"
}

resolve_version() {
    local v
    v="$(grep -o -m1 -E 'DaVinci Resolve (Studio )?[0-9]+(\.[0-9]+)+' "$ROOT/docs/ReadMe.html" 2>/dev/null || true)"
    printf '%s' "${v:-DaVinci Resolve}"
}

check_resolve() {
    [ -f "$ROOT/bin/resolve" ] || die "$(t "DaVinci Resolve not found at $ROOT.
  If it is installed elsewhere, run again with:  --root /path/to/resolve" \
"DaVinci Resolve não encontrado em $ROOT.
  Se estiver instalado em outro lugar, rode de novo com:  --root /caminho/do/resolve")"
    ok "$(resolve_version) — $ROOT"
}

wait_resolve_closed() {
    resolve_running || return 0
    if [ "$ASSUME_YES" = 1 ] || ! have_tty; then
        die "$(t "DaVinci Resolve is running. Close it and run this again." \
                 "O DaVinci Resolve está aberto. Feche-o e rode de novo.")"
    fi
    warn "$(t "DaVinci Resolve is open. Save your work and close it." \
              "O DaVinci Resolve está aberto. Salve seu trabalho e feche-o.")"
    while resolve_running; do
        printf '  %s ' "$(t 'Press Enter once it is closed (Ctrl+C to cancel)...' \
                           'Aperte Enter depois de fechar (Ctrl+C cancela)...')" > "$TTY"
        read -r _ < "$TTY" || true
    done
    ok "$(t "Resolve is closed" "Resolve fechado")"
}

# ------------------------------------------------------------------ getting the tool
SELF_DIR="$(cd "$(dirname "$(readlink -f "${BASH_SOURCE[0]:-$0}")")" 2>/dev/null && pwd || true)"
is_pkg() { [ -x "$1/aac-fix" ] && [ -x "$1/vendor/e9patch/e9tool" ] && [ -f "$1/SHA256SUMS" ]; }

latest_tag() {
    # The /releases/latest redirect names the tag; no API token or rate limit.
    curl -fsSI "https://github.com/$REPO/releases/latest" \
        | tr -d '\r' | awk 'tolower($1)=="location:" {n=split($2,a,"/"); print a[n]}' | tail -1
}

fetch_release() {               # -> sets PKG to an unpacked, verified package
    need curl tar sha256sum
    local tag="$VERSION" file tmp
    if [ -z "$tag" ]; then
        tag="$(latest_tag)"
        [ -n "$tag" ] && [ "$tag" != releases ] || die "$(t "could not find the latest release of $REPO (offline?)" \
                                                            "não achei a última release de $REPO (sem internet?)")"
    fi
    file="$NAME-$tag-linux-x86_64.tar.gz"
    if is_pkg "$PREFIX/$tag/$NAME-$tag-linux-x86_64"; then
        PKG="$PREFIX/$tag/$NAME-$tag-linux-x86_64"; ok "$(t "release $tag already downloaded" "release $tag já baixada")"; return
    fi
    step "$(t "Downloading release $tag" "Baixando a release $tag")"
    tmp="$(mktemp -d)"
    curl -fL --progress-bar -o "$tmp/$file" "https://github.com/$REPO/releases/download/$tag/$file" \
        || { rm -rf "$tmp"; die "$(t "download failed" "falha no download"): $file"; }
    curl -fsSL -o "$tmp/$file.sha256" "https://github.com/$REPO/releases/download/$tag/$file.sha256" \
        || { rm -rf "$tmp"; die "$(t "checksum download failed" "falha ao baixar o checksum")"; }
    # Verify BEFORE unpacking.
    ( cd "$tmp" && sha256sum --quiet -c "$file.sha256" ) \
        || { rm -rf "$tmp"; die "$(t "checksum mismatch -- refusing to use this download" \
                                     "checksum não confere -- download recusado")"; }
    ok "$(t "checksum verified" "checksum verificado")"
    $SUDO mkdir -p "$PREFIX/$tag"
    $SUDO tar -xzf "$tmp/$file" -C "$PREFIX/$tag" --no-same-owner
    rm -rf "$tmp"
    PKG="$PREFIX/$tag/$NAME-$tag-linux-x86_64"
    is_pkg "$PKG" || die "$(t "the downloaded package is incomplete" "o pacote baixado está incompleto")"
}

use_local_or_fetch() {
    if [ -z "$VERSION" ] && [ -n "$SELF_DIR" ] && is_pkg "$SELF_DIR"; then
        # Run from an unpacked tarball: install that copy.
        local tag; tag="$(basename "$SELF_DIR")"; tag="${tag#"$NAME"-}"; tag="${tag%-linux-x86_64}"
        if [ "$SELF_DIR" = "$PREFIX/$tag/$NAME-$tag-linux-x86_64" ]; then PKG="$SELF_DIR"; return; fi
        step "$(t "Copying package $tag" "Copiando o pacote $tag")"
        $SUDO mkdir -p "$PREFIX/$tag"
        $SUDO rm -rf "$PREFIX/$tag/$NAME-$tag-linux-x86_64"
        $SUDO cp -a "$SELF_DIR" "$PREFIX/$tag/$NAME-$tag-linux-x86_64"
        PKG="$PREFIX/$tag/$NAME-$tag-linux-x86_64"
    else
        fetch_release
    fi
}

# ------------------------------------------------------------------ watcher
write_units() {
    local tmp
    tmp="$(mktemp -d)"
    cat > "$tmp/$UNIT.path" <<EOF
[Unit]
Description=Re-apply resolve-linux-patcher when DaVinci Resolve is updated

[Path]
PathChanged=$ROOT/bin/resolve
Unit=$UNIT.service

[Install]
WantedBy=$WANTED
EOF
    cat > "$tmp/$UNIT.service" <<EOF
[Unit]
Description=Re-apply resolve-linux-patcher to DaVinci Resolve if an update undid it

[Service]
Type=oneshot
ExecStart=$CURRENT/install.sh --reapply --root $ROOT
TimeoutStartSec=2h

[Install]
WantedBy=$WANTED
EOF
    $SUDO mkdir -p "$UNIT_DIR"
    $SUDO install -m 0644 "$tmp/$UNIT.path" "$tmp/$UNIT.service" "$UNIT_DIR/"
    rm -rf "$tmp"
    "${SYSTEMCTL[@]}" daemon-reload
    # The path unit catches updates while the machine is on; enabling the
    # service too re-checks once per boot/login, for an update made offline.
    "${SYSTEMCTL[@]}" enable --now "$UNIT.path" >/dev/null 2>&1
    "${SYSTEMCTL[@]}" enable "$UNIT.service" >/dev/null 2>&1
}

remove_units() {
    [ -f "$UNIT_DIR/$UNIT.path" ] || [ -f "$UNIT_DIR/$UNIT.service" ] || return 0
    "${SYSTEMCTL[@]}" disable --now "$UNIT.path" "$UNIT.service" >/dev/null 2>&1 || true
    $SUDO rm -f "$UNIT_DIR/$UNIT.path" "$UNIT_DIR/$UNIT.service"
    "${SYSTEMCTL[@]}" daemon-reload || true
    ok "$(t "auto re-apply watcher removed" "vigia de reaplicação automática removido")"
}

notify() {                      # best effort desktop notification (user scope)
    [ "$SCOPE" = user ] && command -v notify-send >/dev/null 2>&1 || return 0
    notify-send -a "$NAME" -i davinci-resolve "$1" "$2" 2>/dev/null || true
}

patched_and_active() { "$1/aac-fix" status "$ROOT" 2>/dev/null | grep -q 'support: ACTIVE'; }

# ------------------------------------------------------------------ modes
do_install() {
    printf '%s%s%s — %s\n' "$B" "$NAME" "$N" \
        "$(t "AAC, Opus and AC-3 audio for DaVinci Resolve on Linux" \
             "áudio AAC, Opus e AC-3 no DaVinci Resolve para Linux")"
    step "$(t "Checking" "Verificando")"
    need python3 readelf tar sha256sum
    check_resolve
    [ "$SCOPE" = system ] && note "$(t "Resolve is owned by root: sudo will ask for your password." \
                                      "O Resolve pertence ao root: o sudo vai pedir sua senha.")"
    use_local_or_fetch
    $SUDO ln -sfn "$PKG" "$CURRENT"
    if [ -f "$PKG/install.sh" ]; then $SUDO chmod 0755 "$PKG/install.sh"; fi

    wait_resolve_closed
    step "$(t "Patching DaVinci Resolve (takes about a minute)" \
              "Aplicando o patch no DaVinci Resolve (leva cerca de um minuto)")"
    if ! "$PKG/aac-fix" install "$ROOT" 2>&1 | sed 's/^/  /'; then die "$(t "patching failed -- Resolve was left unchanged." \
                                            "o patch falhou -- o Resolve não foi alterado.")
  $(t "If your Resolve version is new, check for a newer release:" "Se sua versão do Resolve é nova, procure uma release mais nova:")
    https://github.com/$REPO/releases"
    fi
    patched_and_active "$PKG" || die "$(t "the patch did not report as active; see the output above" \
                                         "o patch não ficou ativo; veja a saída acima")"
    ok "$(t "patch applied" "patch aplicado")"

    local want="$AUTO"
    if [ "$want" = ask ]; then
        if command -v systemctl >/dev/null 2>&1 && \
           ask_yn "$(t "Re-apply the patch automatically after Resolve updates?" \
                       "Reaplicar o patch sozinho depois das atualizações do Resolve?")" y; then
            want=yes; else want=no; fi
    fi
    if [ "$want" = yes ]; then
        command -v systemctl >/dev/null 2>&1 || die "$(t "systemd not found; use --no-auto" "systemd não encontrado; use --no-auto")"
        write_units
        ok "$(t "auto re-apply watcher installed (systemd $SCOPE units)" \
                "vigia de reaplicação automática instalado (systemd, $( [ "$SCOPE" = user ] && echo 'do usuário' || echo 'do sistema'))")"
    else
        remove_units
        note "$(t "No watcher: after a Resolve update, run this installer again." \
                  "Sem vigia: depois de atualizar o Resolve, rode este instalador de novo.")"
    fi

    # Per user, so not from a root shell; and it needs KDE's compositor.
    if [ "$(id -u)" -ne 0 ] && [ "${XDG_SESSION_TYPE:-}" = wayland ] && \
       [[ "${XDG_CURRENT_DESKTOP:-}" == *KDE* ]] && command -v kwriteconfig6 >/dev/null 2>&1 && \
       ask_yn "$(t "Show Resolve's viewer in HDR (KDE effect; for a 1920x1080 screen with HDR on)?" \
                   "Mostrar o visualizador do Resolve em HDR (efeito do KDE; para tela 1920x1080 com HDR ligado)?")" n; then
        if "$PKG/src/kwin-hdr/setup.sh" install; then ok "$(t "HDR viewer effect installed" "efeito de HDR do visualizador instalado")"
        else warn "$(t "could not install the HDR viewer effect" "não consegui instalar o efeito de HDR")"; fi
    fi

    printf '\n%s%s%s\n' "$G" "$(t "Done! Open DaVinci Resolve: AAC, Opus and AC-3 audio now play." \
                                  "Pronto! Abra o DaVinci Resolve: áudio AAC, Opus e AC-3 agora toca.")" "$N"
    note "$(t "Undo everything:" "Desfazer tudo:")  $CURRENT/install.sh --uninstall"
}

do_uninstall() {
    step "$(t "Restoring DaVinci Resolve's original files" "Restaurando os arquivos originais do DaVinci Resolve")"
    local pkg=""
    if is_pkg "$CURRENT"; then pkg="$CURRENT"; elif [ -n "$SELF_DIR" ] && is_pkg "$SELF_DIR"; then pkg="$SELF_DIR"; fi
    [ -n "$pkg" ] || die "$(t "no installed copy of $NAME found in $PREFIX" "nenhuma cópia de $NAME instalada em $PREFIX")"
    check_resolve
    wait_resolve_closed
    if ! "$pkg/aac-fix" uninstall "$ROOT" 2>&1 | sed 's/^/  /'; then
        die "$(t "restore failed" "falha ao restaurar")"
    fi
    remove_units
    if [ -x "$pkg/src/kwin-hdr/setup.sh" ]; then "$pkg/src/kwin-hdr/setup.sh" remove || true; fi
    if ask_yn "$(t "Also delete the downloaded tool ($PREFIX)?" "Apagar também a ferramenta baixada ($PREFIX)?")" y; then
        # Never rm -rf anything but our own directory.
        case "$PREFIX" in */"$NAME") $SUDO rm -rf -- "$PREFIX"; ok "$(t "removed" "removido") $PREFIX" ;; esac
    fi
    printf '\n%s%s%s\n' "$G" "$(t "DaVinci Resolve is back to its original state." \
                                  "O DaVinci Resolve voltou ao estado original.")" "$N"
}

do_status() {
    local pkg=""
    if is_pkg "$CURRENT"; then pkg="$CURRENT"; elif [ -n "$SELF_DIR" ] && is_pkg "$SELF_DIR"; then pkg="$SELF_DIR"; fi
    [ -n "$pkg" ] || die "$(t "$NAME is not installed (no copy in $PREFIX)" "$NAME não está instalado (nada em $PREFIX)")"
    note "$(t "tool:" "ferramenta:") $(readlink -f "$pkg")"
    "$pkg/aac-fix" status "$ROOT"
    if "${SYSTEMCTL[@]}" is-enabled "$UNIT.path" >/dev/null 2>&1; then
        ok "$(t "auto re-apply after updates: on" "reaplicação automática após atualizações: ligada")"
    else
        note "$(t "auto re-apply after updates: off" "reaplicação automática após atualizações: desligada")"
    fi
}

# What the watcher runs.  An update rewrites the binary and libraries over a
# while, so wait for the tree to settle and for any installer to finish before
# touching it, then re-apply only if the patch is actually gone.
do_reapply() {
    local pkg="$CURRENT" last waited=0
    is_pkg "$pkg" || exit 0
    exec 9>"${XDG_RUNTIME_DIR:-/tmp}/$NAME.lock"
    flock -n 9 || exit 0
    patched_and_active "$pkg" && exit 0
    stamp() { stat -c '%Y' "$ROOT/bin/resolve" "$ROOT/libs" 2>/dev/null | tr '\n' ' '; }
    last="$(stamp)"
    while :; do
        sleep 30; waited=$((waited + 30))
        [ "$waited" -ge 7200 ] && exit 1
        [ "$(stamp)" = "$last" ] || { last="$(stamp)"; continue; }
        pgrep -f -i 'davinci_resolve.*\.run|DaVinci.*Installer' >/dev/null 2>&1 && continue
        resolve_running && continue
        [ "$waited" -ge 90 ] && break
    done
    patched_and_active "$pkg" && exit 0
    [ -f "$ROOT/bin/resolve" ] || exit 0
    if "$pkg/aac-fix" install "$ROOT"; then
        notify "DaVinci Resolve" "$(t "Resolve was updated: audio patch re-applied." \
                                     "O Resolve foi atualizado: patch de áudio reaplicado.")"
    else
        notify "DaVinci Resolve" "$(t "Resolve was updated but the audio patch could not be re-applied. Check for a new release of $NAME." \
                                     "O Resolve foi atualizado mas o patch de áudio não pôde ser reaplicado. Procure uma release nova do $NAME.")"
        exit 1
    fi
}

case "$MODE" in
    install)   do_install ;;
    uninstall) do_uninstall ;;
    status)    do_status ;;
    reapply)   do_reapply ;;
esac
