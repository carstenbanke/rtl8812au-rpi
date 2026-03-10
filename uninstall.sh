#!/bin/bash
# =============================================================================
# RTL8812AU WLAN Adapter - Deinstallation
# =============================================================================

set -e

RED='\033[0;31m'
GREEN='\033[0;32m'
BLUE='\033[0;34m'
NC='\033[0m'

ok()   { echo -e "${GREEN}[OK]${NC}    $*"; }
info() { echo -e "${BLUE}[INFO]${NC}  $*"; }

if [[ $EUID -ne 0 ]]; then
    echo "Bitte als root ausfuehren: sudo ./uninstall.sh"
    exit 1
fi

echo ""
echo "========================================================"
echo "  RTL8812AU - Deinstallation"
echo "========================================================"
echo ""

# Modul entladen
info "Entlade Treiber-Modul..."
rmmod 8812au   2>/dev/null && ok "8812au entladen"   || true
rmmod 88XXau   2>/dev/null && ok "88XXau entladen"   || true

# DKMS entfernen
info "Entferne DKMS-Eintraege..."
for ver in $(dkms status 2>/dev/null | grep "8812au" | grep -oP '\d+\.\d+[\d.]*'); do
    dkms remove "8812au/${ver}" --all 2>/dev/null && ok "DKMS-Eintrag entfernt: 8812au/${ver}" || true
done

# Quellen entfernen
info "Entferne Quelldateien aus /usr/src..."
rm -rf /usr/src/8812au-* 2>/dev/null && ok "Quelldateien entfernt" || true

# Autostart entfernen
info "Entferne Autostart-Eintrag..."
sed -i '/^8812au/d' /etc/modules 2>/dev/null && ok "Autostart-Eintrag entfernt" || true

# Modul-Datei entfernen (falls manuell installiert)
find /lib/modules -name "8812au.ko*" -delete 2>/dev/null || true
depmod -a

echo ""
ok "Deinstallation abgeschlossen. Bitte neu starten: sudo reboot"
echo ""
