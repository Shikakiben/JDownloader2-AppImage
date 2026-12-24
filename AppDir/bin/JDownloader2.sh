#!/bin/sh

JDDIR="$HOME/.local/share/JDownloader2"
BIN_DIR="$(dirname "$0")"
APPDIR="${APPDIR:-$(CDPATH= cd -- "$BIN_DIR/.." && pwd)}"
HELPER="$APPDIR/bin/jd-tray"
AGENT="$APPDIR/bin/jd-tray-agent.jar"
JAVA_BIN="$(command -v java 2>/dev/null || echo java)"

if [ ! -s "$JDDIR/JDownloader.jar" ]; then
    rm -rf "$JDDIR/JDownloader.jar" "$JDDIR/Core.jar" "$JDDIR/update" "$JDDIR/tmp" 2>/dev/null
    mkdir -p "$JDDIR"
    install -m644 "$BIN_DIR/JDownloader.jar" "$JDDIR/JDownloader.jar"
fi

mkdir -p "$JDDIR/cfg"

# Enable JDownloader's local API (loopback only) so jd-tray can control it.
PORT=3128
if [ -x "$HELPER" ]; then
    PORT="$("$HELPER" --prepare-config "$JDDIR/cfg" 2>/dev/null || echo 3128)"
fi

# Start the StatusNotifierItem/AppIndicator tray helper (single instance).
if [ -x "$HELPER" ]; then
    "$HELPER" \
        --icon "$APPDIR/.DirIcon" \
        --port "$PORT" \
        --java "$JAVA_BIN" \
        --jar "$JDDIR/JDownloader.jar" \
        --data-dir "$JDDIR" \
        >/dev/null 2>&1 &
fi

if [ -r "$AGENT" ]; then
    exec "$JAVA_BIN" -javaagent:"$AGENT" -jar "$JDDIR/JDownloader.jar" "$@"
else
    exec "$JAVA_BIN" -jar "$JDDIR/JDownloader.jar" "$@"
fi
