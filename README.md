# RTL8812AU / RTL8821AU WLAN Adapter

**5 GHz USB WLAN auf dem Raspberry Pi - Treiber-Installation und Kernel-Treiber-Lernprojekt**

Dieses Repository verbindet zwei Dinge:

1. **Sofort-Installation** - ein Script das den Adapter auf jedem Debian/Raspberry Pi zum Laufen bringt
2. **Lernprojekt** - ein selbst geschriebener Linux-Kernel-Treiber, der Schritt fuer Schritt zeigt wie USB-Treiber im Linux-Kernel funktionieren

---

## Schnellstart (5 Minuten)

```bash
git clone <dieses-repo>
cd 5GH_cab
sudo ./install.sh
```

Das Script installiert alles automatisch und konfiguriert den Autostart.

**Voraussetzungen:**
- Raspberry Pi mit Raspberry Pi OS (Debian-basiert)
- Debian 11, 12 oder 13
- Ubuntu 22.04 oder neuer
- Internetzugang fuer den Download

---

## Unterstuetzte Hardware

| Chip        | USB VID:PID | Band         | Standard  |
|-------------|-------------|--------------|-----------|
| RTL8812AU   | 0bda:0811   | 2.4 + 5 GHz  | 802.11ac  |
| RTL8821AU   | 0bda:0811   | 2.4 + 5 GHz  | 802.11ac  |

Adapter erkennen:
```bash
lsusb | grep 0bda
```

---

## Was das Install-Script macht

```
1. Kernel-Headers pruefen / installieren
2. Build-Werkzeuge installieren (git, make, dkms)
3. Firmware pruefen / installieren (firmware-realtek)
4. Treiber-Quellcode herunterladen
5. Mit DKMS bauen und installieren
   (DKMS = Treiber ueberlebt Kernel-Updates automatisch)
6. Treiber laden und WLAN-Interface pruefen
7. Autostart in /etc/modules konfigurieren
```

Deinstallation:
```bash
sudo ./uninstall.sh
```

---

## Nach der Installation

WLAN-Netze anzeigen:
```bash
sudo iw dev wlan0 scan | grep SSID
```

Verbinden (interaktiv):
```bash
sudo nmtui
```

5 GHz Netz erzwingen (nur AC-Netze anzeigen):
```bash
sudo iw dev wlan0 scan | grep -A5 "VHT"
```

---

## Troubleshooting

| Problem | Loesung |
|---------|---------|
| Kein wlan-Interface | `dmesg \| grep -i rtl` |
| Treiber laedt nicht | `sudo modprobe 8812au` |
| Nach Kernel-Update weg | DKMS sollte auto-rebuilden: `dkms status` |
| Immer noch kein WLAN | `sudo ./uninstall.sh && sudo ./install.sh` |

```bash
# Detaillierte Diagnose
dmesg | grep -iE "8812|rtl|wlan"
lsmod | grep 8812
iw dev
```

---

## Lernprojekt: Kernel-Treiber von Grund auf

In `src/` liegt ein selbst geschriebener Lern-Treiber der zeigt, wie Linux-Kernel-Treiber
fuer USB-WLAN-Adapter funktionieren. Der Treiber wurde Schritt fuer Schritt entwickelt
und jede Funktion ist ausfuehrlich kommentiert.

### Was du lernst

**USB-Subsystem:**
- Wie `probe()` und `disconnect()` funktionieren
- USB Control Transfers vs. Bulk Transfers
- Endpoint-Erkennung und -Auswahl
- DMA-sicherer Speicher (`kmalloc` vs. Stack)

**Kernel-Grundlagen:**
- `kzalloc`, `kfree` - Kernel-Heap
- `dev_info`, `dev_err` - Geraete-Logging
- `BIT()`, `get_unaligned_le32()` - Bit-Operationen
- `request_firmware()` - Firmware-Subsystem
- `module_usb_driver()` - Modul-Registrierung

**Hardware-Initialisierung:**
- Power-On-Sequenzen
- Register-Isolation und -Freigabe
- Firmware-Header parsen
- USB-Adressraum-Kartierung

### Entwicklungsschritte

| Schritt | Inhalt | Erkenntnisse |
|---------|--------|--------------|
| 1-3 | USB probe/disconnect, Control Transfers | Grundgeruest eines USB-Treibers |
| 4 | Power-On Sequence (APFM_ONMAC, ISO_MD2PP) | Chips brauchen Init vor Register-Zugriff |
| 5 | Firmware laden (request_firmware) | Kernel Firmware-Subsystem |
| 6a | USB Endpoint-Erkennung | USB Descriptor-Auswertung |
| 6b | Firmware-Upload Versuch (REG_MCUFWDL) | Register-Zugriff schlaegt fehl → Forschung |
| 7 | MCU-Reset + Adress-Scan | Entdeckung: USB-Bridge hat eigenes Boot-Protokoll |

### Kernbefund: Die Register-Grenze

Durch systematischen Adress-Scan haben wir entdeckt:

```
[OK]    0x0000 - 0x000C  ← direkt per USB erreichbar
[BLOCK] 0x0010 - 0x00FF  ← gesperrt bis Firmware laeuft
[OK]    0x0100+           ← wieder erreichbar (aber spiegelt Dummy-Wert)
```

Die USB-Bridge des RTL8812AU hat im Boot-ROM einen eigenen Protokoll-Handler.
Bevor die Firmware hochgeladen ist, werden Register-Reads mit einem Default-Wert
beantwortet. Der echte Firmware-Upload benoetigt ein chip-spezifisches Boot-Protokoll
das nicht oeffentlich dokumentiert ist.

Dieses Ergebnis erklaert warum der RTL8812AU **keinen Mainline-Kernel-Treiber** hat:
Realtek hat das Boot-Protokoll nie oeffentlich dokumentiert. Die Community-Treiber
haben es durch Reverse-Engineering des Windows-Treibers rekonstruiert.

### Treiber bauen und testen (Lernzwecke)

```bash
cd src/
make
sudo insmod rtl8812au_usb.ko
dmesg | tail -30        # Chip-Info + Adress-Scan anschauen
sudo rmmod rtl8812au_usb
make clean
```

---

## Projektstruktur

```
5GH_cab/
├── install.sh          # Installer fuer GitHub-Nutzer
├── uninstall.sh        # Saubere Deinstallation
├── README.md           # Diese Datei
└── src/
    ├── rtl8812au_usb.c # Lern-Treiber (ausfuehrlich kommentiert)
    └── Makefile
```

---

## Technische Details

**Chip-Architektur RTL8812AU:**
```
USB-Host
   |
   | USB Control Transfers (EP0)
   |
[USB-Bridge ROM]
   |                    |
[Direkte Register]  [MAC-Register-Bus]
 0x0000-0x000C       0x0010-0x00FF
 (immer aktiv)       (nur nach FW-Start)
   |
[8051-CPU]
   - laedt Firmware aus internem ROM
   - initialisiert MAC-Register-Bus
   - macht REG_MCUFWDL etc. erreichbar
```

**Firmware:**
- Datei: `/lib/firmware/rtw88/rtw8812a_fw.bin`
- Paket: `firmware-realtek`
- Format: RTW88 Header (48 Bytes) + 8051 CPU-Code (26982 Bytes)
- Signatur: `0x9501`

---

## Lizenz

GPL v2 - gleiche Lizenz wie der Linux-Kernel

---

*Entwickelt auf einem Raspberry Pi 4 mit Kernel 6.12 als Lernprojekt fuer Linux-Kernel-Treiber-Entwicklung.*
