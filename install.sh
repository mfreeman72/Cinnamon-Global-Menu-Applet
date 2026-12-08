#!/usr/bin/env bash
#
# Install the Cinnamon Global Menu applet for the current user.
#
#   ./install.sh              install the applet and enable the GTK menu module
#   ./install.sh --uninstall  remove the applet and the GTK module setting
#
set -euo pipefail

UUID="globalmenu@cinnamon.local"
MODULE="appmenu-gtk-module"
SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
SRC_DIR="$SCRIPT_DIR/files/$UUID"
APPLET_DIR="${XDG_DATA_HOME:-$HOME/.local/share}/cinnamon/applets/$UUID"
GTK_INI="${XDG_CONFIG_HOME:-$HOME/.config}/gtk-3.0/settings.ini"
XSETTINGS_SCHEMA="org.cinnamon.settings-daemon.plugins.xsettings"

# Header bar applications keep their menus in a hamburger button, which only an
# in-process GTK module can read.  It is built here and listed by absolute path
# in enabled-gtk-modules, which XSettings accepts.
OPTIONS_MODULE_DIR="${XDG_DATA_HOME:-$HOME/.local/share}/cinnamon-globalmenu"
OPTIONS_MODULE_FILE="$OPTIONS_MODULE_DIR/libglobalmenu-options.so"
OPTIONS_MODULE_SRC="$SCRIPT_DIR/module/globalmenu-options.c"

# GTK4 has no module system and exports no menus, so the GTK4 options reader is
# a library that the session preloads into its applications; it does nothing
# anywhere but inside a GTK4 process.  The preload goes into ~/.xsessionrc,
# which Xsession sources before the session starts, so it reaches every
# application of the session.  environment.d is only read by systemd, not by
# the desktop session, so older installs that used it are cleaned up.
GTK4_MODULE_FILE="$OPTIONS_MODULE_DIR/libglobalmenu-gtk4.so"
GTK4_MODULE_SRC="$SCRIPT_DIR/module/globalmenu-gtk4.c"
GTK4_ENV_FILE="${XDG_CONFIG_HOME:-$HOME/.config}/environment.d/50-cinnamon-globalmenu.conf"
GTK4_XSESSIONRC="$HOME/.xsessionrc"
GTK4_BLOCK_START="# >>> cinnamon-globalmenu >>>"
GTK4_BLOCK_END="# <<< cinnamon-globalmenu <<<"

info() { printf '%s\n' "$*"; }
warn() { printf '!  %s\n' "$*" >&2; }

module_installed() {
    compgen -G "/usr/lib/*/gtk-3.0/modules/libappmenu-gtk-module.so" >/dev/null 2>&1 ||
        compgen -G "/usr/lib/gtk-3.0/modules/libappmenu-gtk-module.so" >/dev/null 2>&1
}

# Build the module that exports header bar menus as an "Options" menu.
build_options_module() {
    if [ ! -f "$OPTIONS_MODULE_SRC" ]; then
        warn "missing the Options module source at $OPTIONS_MODULE_SRC"
        return 0
    fi
    if ! command -v gcc >/dev/null 2>&1 || ! pkg-config --exists gtk+-3.0; then
        warn "gcc or the GTK 3 development headers are missing, so applications"
        warn "with a header bar menu will not get an Options menu. Install them:"
        warn "    sudo apt-get install gcc libgtk-3-dev"
        return 0
    fi

    mkdir -p "$OPTIONS_MODULE_DIR"
    # Build beside the target and rename it into place: applications may have
    # the old library mapped, and writing over a mapped file crashes them.
    tmp="$OPTIONS_MODULE_FILE.tmp.$$"
    if gcc -shared -fPIC -O2 -o "$tmp" "$OPTIONS_MODULE_SRC" \
            $(pkg-config --cflags --libs gtk+-3.0); then
        mv -f "$tmp" "$OPTIONS_MODULE_FILE"
        info "Built the Options menu module at $OPTIONS_MODULE_FILE"
    else
        rm -f "$tmp"
        warn "could not build the Options menu module"
    fi
}

# Build the library that reads header bar menus of GTK4 applications.
build_gtk4_module() {
    if [ ! -f "$GTK4_MODULE_SRC" ]; then
        warn "missing the GTK4 Options module source at $GTK4_MODULE_SRC"
        return 0
    fi
    if ! command -v gcc >/dev/null 2>&1 || ! pkg-config --exists gio-2.0; then
        warn "gcc or the GLib development headers are missing, so GTK4 applications"
        warn "will not get an Options menu. Install them:"
        warn "    sudo apt-get install gcc libglib2.0-dev"
        return 0
    fi

    mkdir -p "$OPTIONS_MODULE_DIR"
    # Same as the GTK3 module: never write over a library another process may
    # have mapped (every application of the session preloads this one).
    tmp="$GTK4_MODULE_FILE.tmp.$$"
    if gcc -shared -fPIC -O2 -o "$tmp" "$GTK4_MODULE_SRC" \
            $(pkg-config --cflags --libs gio-2.0) -ldl; then
        mv -f "$tmp" "$GTK4_MODULE_FILE"
        info "Built the GTK4 Options module at $GTK4_MODULE_FILE"
    else
        rm -f "$tmp"
        warn "could not build the GTK4 Options module"
    fi
}

# The session does not read environment.d (systemd does), so the preload is put
# into ~/.xsessionrc, which Xsession sources for cinnamon-session and everything
# it starts.  The file is the user's, so only the marked block is touched.
# Applications already running keep their environment; a new login is needed for
# them, but the applet adds the preload to the applications launched from the
# panel as soon as it starts.
enable_gtk4_preload() {
    [ -f "$GTK4_MODULE_FILE" ] || return 0

    python3 - "$GTK4_XSESSIONRC" "$GTK4_MODULE_FILE" \
        "$GTK4_BLOCK_START" "$GTK4_BLOCK_END" <<'PY'
import sys

path, module, start, end = sys.argv[1:5]

try:
    with open(path) as handle:
        lines = handle.read().splitlines()
except FileNotFoundError:
    lines = []

kept = []
skipping = False
for line in lines:
    if line.strip() == start:
        skipping = True
        continue
    if skipping:
        if line.strip() == end:
            skipping = False
        continue
    kept.append(line)

while kept and not kept[-1].strip():
    kept.pop()

block = [
    start,
    "# GTK4 applications keep their header bar menus inside the process (GTK4 has",
    "# no modules and exports no menus), so this library is preloaded to read them",
    "# and show them as the applet's Options menu.  It does nothing in a process",
    "# that does not load GTK4.",
    'LD_PRELOAD="%s${LD_PRELOAD:+:$LD_PRELOAD}"' % module,
    "export LD_PRELOAD",
    end,
]

with open(path, "w") as handle:
    handle.write("\n".join(kept + ([""] if kept else []) + block) + "\n")
PY
    info "Enabled the GTK4 Options preload in $GTK4_XSESSIONRC"
    remove_old_gtk4_env_file
}

# Older installs put the preload into environment.d, which the desktop session
# never reads; drop that file again.
remove_old_gtk4_env_file() {
    [ -f "$GTK4_ENV_FILE" ] || return 0
    if grep -q 'cinnamon-globalmenu' "$GTK4_ENV_FILE"; then
        rm -f "$GTK4_ENV_FILE"
        info "Removed the old $GTK4_ENV_FILE"
    fi
}

disable_gtk4_preload() {
    remove_old_gtk4_env_file
    [ -f "$GTK4_XSESSIONRC" ] || return 0

    python3 - "$GTK4_XSESSIONRC" "$GTK4_BLOCK_START" "$GTK4_BLOCK_END" <<'PY'
import os
import sys

path, start, end = sys.argv[1:4]

with open(path) as handle:
    lines = handle.read().splitlines()

kept = []
skipping = False
for line in lines:
    if line.strip() == start:
        skipping = True
        continue
    if skipping:
        if line.strip() == end:
            skipping = False
        continue
    kept.append(line)

while kept and not kept[-1].strip():
    kept.pop()

if kept:
    with open(path, "w") as handle:
        handle.write("\n".join(kept) + "\n")
else:
    os.remove(path)
PY
    info "Removed the GTK4 Options preload from $GTK4_XSESSIONRC"
}

# Flatpak applications run in a sandbox: neither the preload nor the applet's
# menu registry is visible inside it.  The library directory is mounted
# read-only, the library is put into LD_PRELOAD and the applet's registry is
# opened to the application, so GTK4 Flatpak applications get the same Options
# menu as the ones installed on the system.
FLATPAK_OPTIONS_SERVICE="org.cinnamon.GlobalMenu"

enable_flatpak_access() {
    command -v flatpak >/dev/null 2>&1 || return 0
    [ -f "$GTK4_MODULE_FILE" ] || return 0

    local apps app
    apps=$(flatpak list --app --columns=application 2>/dev/null || true)
    [ -n "$apps" ] || return 0

    while IFS= read -r app; do
        [ -n "$app" ] || continue
        flatpak override --user \
            --filesystem="$OPTIONS_MODULE_DIR:ro" \
            --env="LD_PRELOAD=$GTK4_MODULE_FILE" \
            --talk-name="$FLATPAK_OPTIONS_SERVICE" "$app" >/dev/null 2>&1 || true
    done <<< "$apps"
    info "Gave Flatpak applications the GTK4 menu reader"
}

disable_flatpak_access() {
    command -v flatpak >/dev/null 2>&1 || return 0

    local apps app
    apps=$(flatpak list --app --columns=application 2>/dev/null || true)
    [ -n "$apps" ] || return 0

    while IFS= read -r app; do
        [ -n "$app" ] || continue
        flatpak override --user \
            --nofilesystem="$OPTIONS_MODULE_DIR" \
            --unset-env=LD_PRELOAD \
            --no-talk-name="$FLATPAK_OPTIONS_SERVICE" "$app" >/dev/null 2>&1 || true
    done <<< "$apps"
    info "Took the GTK4 menu reader back from Flatpak applications"
}

install_applet() {
    [ -f "$SRC_DIR/applet.js" ] || { warn "missing applet sources at $SRC_DIR"; exit 1; }
    if ! module_installed; then
        warn "appmenu-gtk3-module is not installed: GTK applications will keep"
        warn "their menus inside the window. Install it with:"
        warn "    sudo apt-get install appmenu-gtk3-module"
    fi
    mkdir -p "$(dirname "$APPLET_DIR")"
    rm -rf "$APPLET_DIR"
    cp -r "$SRC_DIR" "$APPLET_DIR"
    info "Installed applet to $APPLET_DIR"
}

# GTK3 applications keep their menu bar inside the window.  appmenu-gtk3-module
# hooks GtkMenuBar, exports it as a GMenuModel and points the window at it with
# _GTK_MENUBAR_OBJECT_PATH; the applet reads that model for the panel.  Cinnamon's
# settings daemon advertises the modules it loads through XSettings, so adding
# the module to enabled-gtk-modules covers every GTK3 application started
# afterwards in this session.
enable_gtk_module() {
    cleanup_gtk_ini
    gtk_modules add
    reload_gtk_settings
}

disable_gtk_module() {
    gtk_modules remove
    cleanup_gtk_ini
    reload_gtk_settings
}

# Cinnamon's settings daemon reads enabled-gtk-modules when it starts and only
# then publishes it over XSettings, so restart it to make the new list reach the
# applications started from now on.
reload_gtk_settings() {
    local unit='app-cinnamon\x2dsettings\x2ddaemon\x2dxsettings@autostart.service'
    systemctl --user is-active "$unit" >/dev/null 2>&1 || return 0
    if systemctl --user restart "$unit" >/dev/null 2>&1; then
        info "Restarted the XSettings daemon so new applications pick up the change"
    fi
}

# Print the enabled-gtk-modules list with MODULE added or removed, keeping the
# modules that were already there.
gtk_modules_value() {
    python3 - "$1" "$2" "${MODULES[@]}" <<'PY'
import ast
import sys

entries = sys.argv[2].strip()
if entries.startswith("@as "):
    entries = entries[4:]
try:
    modules = [str(entry) for entry in ast.literal_eval(entries)] if entries else []
except (SyntaxError, ValueError):
    modules = []

wanted = sys.argv[3:]
if sys.argv[1] == "add":
    for module in wanted:
        if module not in modules:
            modules.append(module)
    # The Options module has to be loaded before appmenu-gtk-module: it turns
    # that module off for the programs the applet's settings leave alone, and
    # appmenu reads the variable only once, while it is loaded.
    for module in wanted:
        if module == "appmenu-gtk-module" or module not in modules:
            continue
        if "appmenu-gtk-module" in modules:
            index = modules.index("appmenu-gtk-module")
            if modules.index(module) > index:
                modules.remove(module)
                modules.insert(index, module)
elif sys.argv[1] == "remove":
    modules = [module for module in modules if module not in wanted]

print(repr(modules))
PY
}

gtk_modules() {
    local action="$1" current updated
    local MODULES=("$MODULE" "$OPTIONS_MODULE_FILE")
    if ! command -v gsettings >/dev/null 2>&1 ||
       ! gsettings list-schemas | grep -qx "$XSETTINGS_SCHEMA"; then
        warn "$XSETTINGS_SCHEMA is not installed; GTK3 applications will not export menus."
        return 0
    fi

    current="$(gsettings get "$XSETTINGS_SCHEMA" enabled-gtk-modules)"
    updated="$(gtk_modules_value "$action" "$current")"

    if [ "$updated" = "$current" ]; then
        if [ "$action" = add ]; then
            info "GTK menu module already enabled"
        else
            info "GTK menu module already disabled"
        fi
        return 0
    fi

    gsettings set "$XSETTINGS_SCHEMA" enabled-gtk-modules "$updated"
    if [ "$action" = add ]; then
        info "Enabled the $MODULE GTK module for new applications"
    else
        info "Disabled the $MODULE GTK module for new applications"
    fi
}

# Older versions of this script put the module into GTK's settings.ini, which
# Cinnamon's settings daemon ignores; drop that line again so the module is not
# listed twice.
cleanup_gtk_ini() {
    [ -f "$GTK_INI" ] || return 0

    python3 - "$GTK_INI" "$MODULE" <<'PY'
import os
import sys

path, module = sys.argv[1], sys.argv[2]
with open(path) as handle:
    lines = handle.read().splitlines()

changed = False
for index, line in enumerate(lines):
    if line.split("=", 1)[0].strip() != "gtk-modules":
        continue
    current = line.split("=", 1)[1] if "=" in line else ""
    entries = current.replace(",", ":").split(":")
    kept = [entry for entry in entries if entry and entry != module]
    if len(kept) != len([entry for entry in entries if entry]):
        if kept:
            lines[index] = "gtk-modules=%s" % ":".join(kept)
        else:
            lines.pop(index)
        changed = True
    break

if changed:
    if any(line.strip() and not line.strip().startswith("[") for line in lines):
        with open(path, "w") as handle:
            handle.write("\n".join(lines) + "\n")
        print("Removed %s from gtk-modules in %s" % (module, path))
    else:
        os.remove(path)
        print("Removed %s from gtk-modules; %s only held that setting and is gone" % (module, path))
PY
}

uninstall() {
    disable_flatpak_access
    rm -rf "$APPLET_DIR"
    info "Removed $APPLET_DIR"
    rm -rf "$OPTIONS_MODULE_DIR"
    info "Removed $OPTIONS_MODULE_DIR"
    disable_gtk4_preload
    disable_gtk_module
    info "Log out and back in to unload the GTK module from new applications."
}

# Cinnamon's theme keeps the stylesheets it has already read, so a changed
# stylesheet.css is only picked up when the theme is loaded again; reload the
# applet too, so new applet.js code is in use straight away.
refresh_cinnamon() {
    gdbus call --session --dest org.Cinnamon --object-path /org/Cinnamon \
        --method org.Cinnamon.Eval \
        "String((function(){ imports.ui.main.themeManager._changeTheme(); imports.ui.extension.reloadExtension('$UUID', imports.ui.extension.Type.APPLET); return 'ok'; })())" \
        >/dev/null 2>&1 || return 0
    info "Reloaded the Cinnamon theme and the applet"
}

add_to_panel_hint() {
    cat <<'EOF'

The applet is installed. To put it on your panel:

  Right-click the panel -> Applets -> (Applets tab) -> Add applets to the panel
  -> select "Cinnamon Global Menu" -> Add to panel -> close, then drag it to the left
  side of the panel next to the window list.

Applications that are already running keep their own menu bar; restart them
once so they pick up the GTK module and publish their menus.

GTK4 applications (Celluloid and other libadwaita programs) get their header
bar menus in the panel too.  The library that reads them is preloaded from
~/.xsessionrc, so applications started after your next login have it; the applet
also adds it to the applications launched from the panel straight away.  A GTK4
application that was already running keeps its own hamburger button until it is
restarted.
EOF
}

case "${1:-}" in
--uninstall)
    uninstall
    ;;
*)
    install_applet
    build_options_module
    build_gtk4_module
    enable_gtk_module
    enable_gtk4_preload
    enable_flatpak_access
    refresh_cinnamon
    add_to_panel_hint
    ;;
esac
