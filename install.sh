#!/bin/bash
# =============================================================================
# RTL8812AU / RTL8821AU WLAN Adapter - Installer fuer Raspberry Pi & Debian
# =============================================================================
# Unterstuetzt:
#   - Raspberry Pi OS (Debian-basiert, arm64/armhf)
#   - Debian 11/12/13
#   - Ubuntu 22.04/24.04
#
# Nutzung:
#   sudo ./install.sh
#
# Was dieses Script macht:
#   1. Voraussetzungen pruefen und installieren
#   2. Firmware sicherstellen (/lib/firmware/rtw88/rtw8812a_fw.bin)
#   3. Kernel-Treiber bauen und mit DKMS dauerhaft installieren
#   4. Installation pruefen
# =============================================================================

set -e  # Bei Fehler sofort abbrechen

# --- Farben ----------------------------------------------------------------
RED='\033[0;31m'
GREEN='\033[0;32m'
YELLOW='\033[1;33m'
BLUE='\033[0;34m'
NC='\033[0m'

ok()   { echo -e "${GREEN}[OK]${NC}    $*"; }
info() { echo -e "${BLUE}[INFO]${NC}  $*"; }
warn() { echo -e "${YELLOW}[WARN]${NC}  $*"; }
fail() { echo -e "${RED}[FAIL]${NC}  $*"; exit 1; }

# --- Konstanten ------------------------------------------------------------
DRIVER_NAME="8812au"
DKMS_VER="5.8.7.4"
FIRMWARE_FILE="/lib/firmware/rtw88/rtw8812a_fw.bin"
DRIVER_DIR="/usr/src/${DRIVER_NAME}-${DKMS_VER}"
REPO_URL="https://github.com/morrownr/8812au-20210629.git"
TMPDIR_BUILD="/tmp/rtl8812au-build-$$"

# --- Root-Check ------------------------------------------------------------
if [[ $EUID -ne 0 ]]; then
    fail "Bitte als root ausfuehren:  sudo ./install.sh"
fi

echo ""
echo "========================================================"
echo "  RTL8812AU WLAN Adapter - Installer"
echo "========================================================"
echo ""

# --- Bereits installiert? --------------------------------------------------
if lsmod | grep -q "^8812au\|^88XXau"; then
    ok "Treiber bereits geladen. Pruefe ob WLAN-Interface sichtbar ist..."
    if ip link show | grep -q wlan; then
        ok "WLAN-Interface gefunden. Installation scheint bereits abgeschlossen."
        ip link show | grep wlan
        exit 0
    fi
fi

# --- System-Info -----------------------------------------------------------
KERNEL=$(uname -r)
ARCH=$(uname -m)
info "Kernel:       $KERNEL"
info "Architektur:  $ARCH"

if [ -f /etc/os-release ]; then
    . /etc/os-release
    info "Betriebssystem: $PRETTY_NAME"
fi
echo ""

# --- Voraussetzungen installieren ------------------------------------------
info "Installiere Voraussetzungen..."

apt-get update -qq

# Kernel-Headers: auf Raspberry Pi anders als auf Standard-Debian
if dpkg -l | grep -q "raspberrypi-kernel-headers"; then
    ok "Raspberry Pi Kernel-Headers bereits installiert"
elif apt-cache show "linux-headers-${KERNEL}" &>/dev/null; then
    apt-get install -y "linux-headers-${KERNEL}"
    ok "Kernel-Headers installiert: linux-headers-${KERNEL}"
elif apt-cache show "raspberrypi-kernel-headers" &>/dev/null; then
    apt-get install -y raspberrypi-kernel-headers
    ok "Raspberry Pi Kernel-Headers installiert"
else
    warn "Kernel-Headers nicht gefunden. Versuche rpi-update..."
    apt-get install -y raspberrypi-kernel-headers || \
        fail "Kernel-Headers konnten nicht installiert werden. Bitte manuell pruefen."
fi

# Build-Werkzeuge
apt-get install -y git make dkms bc build-essential
ok "Build-Werkzeuge installiert (git, make, dkms, bc)"

# --- Firmware sicherstellen ------------------------------------------------
echo ""
info "Pruefe Firmware..."

if [ -f "$FIRMWARE_FILE" ]; then
    ok "Firmware vorhanden: $FIRMWARE_FILE"
    ls -lh "$FIRMWARE_FILE"
else
    info "Firmware nicht gefunden - installiere firmware-realtek..."
    apt-get install -y firmware-realtek
    if [ -f "$FIRMWARE_FILE" ]; then
        ok "Firmware installiert: $FIRMWARE_FILE"
    else
        warn "firmware-realtek installiert, aber $FIRMWARE_FILE nicht gefunden."
        warn "Versuche linux-firmware..."
        apt-get install -y linux-firmware
        [ -f "$FIRMWARE_FILE" ] && ok "Firmware installiert" || \
            fail "Firmware konnte nicht installiert werden."
    fi
fi

# --- Treiber bauen und installieren ----------------------------------------
echo ""
info "Lade Treiber-Quellcode herunter..."

mkdir -p "$TMPDIR_BUILD"
cd "$TMPDIR_BUILD"

git clone --depth=1 "$REPO_URL" driver
cd driver

# Treiber-Version aus Makefile lesen (fuer DKMS)
DRV_VER=$(grep "^VERSION" Makefile 2>/dev/null | head -1 | sed 's/.*= *//' | tr -d ' ' || echo "$DKMS_VER")
info "Treiber-Version: $DRV_VER"

# --- DKMS-Installation (Treiber ueberlebt Kernel-Updates!) -----------------
info "Installiere via DKMS (dauerhaft, survives Kernel-Updates)..."

# Alte DKMS-Version entfernen falls vorhanden
dkms remove "${DRIVER_NAME}/${DRV_VER}" --all 2>/dev/null || true

# Quellen nach /usr/src kopieren
TARGET_DIR="/usr/src/${DRIVER_NAME}-${DRV_VER}"
rm -rf "$TARGET_DIR"
mkdir -p "$TARGET_DIR"
cp -a . "$TARGET_DIR/"

# dkms.conf anlegen falls nicht vorhanden
if [ ! -f "$TARGET_DIR/dkms.conf" ]; then
    cat > "$TARGET_DIR/dkms.conf" << EOF
PACKAGE_NAME="${DRIVER_NAME}"
PACKAGE_VERSION="${DRV_VER}"
BUILT_MODULE_NAME[0]="${DRIVER_NAME}"
DEST_MODULE_LOCATION[0]="/updates"
AUTOINSTALL="yes"
EOF
fi

dkms add "${DRIVER_NAME}/${DRV_VER}"
dkms build "${DRIVER_NAME}/${DRV_VER}"
dkms install "${DRIVER_NAME}/${DRV_VER}"

ok "DKMS-Installation abgeschlossen"

# --- Treiber laden ---------------------------------------------------------
echo ""
info "Lade Treiber..."

# Evtl. konfliktierenden Treiber entladen
rmmod 88XXau 2>/dev/null || true
rmmod 8812au 2>/dev/null || true

modprobe "${DRIVER_NAME}" || {
    # Fallback: direkt laden
    find /lib/modules/"$KERNEL" -name "${DRIVER_NAME}.ko*" | head -1 | \
        xargs -I{} sh -c 'insmod {} || true'
}

sleep 3  # Warten bis Interface erscheint

# --- Ergebnis pruefen ------------------------------------------------------
echo ""
echo "========================================================"
echo "  Ergebnis"
echo "========================================================"

if lsmod | grep -qE "^8812au|^88XXau"; then
    ok "Treiber aktiv: $(lsmod | grep -E '8812au|88XXau' | awk '{print $1}')"
else
    warn "Treiber-Modul nicht in lsmod sichtbar - pruefe dmesg"
fi

WLAN_IF=$(ip link show | grep -oP '(?<=\d: )wlan\S+' | head -1)
if [ -n "$WLAN_IF" ]; then
    ok "WLAN-Interface erkannt: $WLAN_IF"
    echo ""
    echo "  Adapter-Details:"
    iw dev "$WLAN_IF" info 2>/dev/null | head -8 | sed 's/^/    /'
else
    warn "Kein WLAN-Interface sichtbar - pruefe mit: ip link show && dmesg | tail -20"
fi

# --- Autostart konfigurieren -----------------------------------------------
echo ""
info "Konfiguriere Autostart..."

# Modul beim Boot laden
if ! grep -q "^${DRIVER_NAME}" /etc/modules 2>/dev/null; then
    echo "${DRIVER_NAME}" >> /etc/modules
    ok "${DRIVER_NAME} zu /etc/modules hinzugefuegt (startet beim Boot)"
else
    ok "${DRIVER_NAME} bereits in /etc/modules"
fi

# --- Aufraeumen ------------------------------------------------------------
cd /
rm -rf "$TMPDIR_BUILD"

echo ""
echo "========================================================"
echo "  Installation abgeschlossen!"
echo "========================================================"
echo ""
echo "  Naechste Schritte:"
echo "    1. WLAN-Netze anzeigen:  sudo iw dev wlan0 scan | grep SSID"
echo "    2. Verbinden via nmtui:  sudo nmtui"
echo "    3. Neustart testen:      sudo reboot"
echo ""
echo "  Bei Problemen:"
echo "    dmesg | grep -i rtl"
echo "    sudo ./uninstall.sh && sudo ./install.sh"
echo ""
