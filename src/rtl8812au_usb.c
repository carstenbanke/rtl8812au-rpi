#include <linux/module.h>
#include <linux/usb.h>
#include <linux/slab.h>
#include <linux/unaligned.h>
#include <linux/delay.h>    /* msleep()           */
#include <linux/bitops.h>   /* BIT()              */
#include <linux/firmware.h> /* request_firmware() */

#define RTL8812AU_VENDOR_ID  0x0bda
#define RTL8812AU_PRODUCT_ID 0x0811
#define RTL8812AU_FW_PATH    "rtw88/rtw8812a_fw.bin"

/* Realtek USB Vendor-Requests */
#define RTL_USB_CMD_READ    0x05
#define RTL_USB_CMD_WRITE   0x05

/* ------------------------------------------------------------------ *
 * Chip-Register                                                        *
 * ------------------------------------------------------------------ */
#define REG_SYS_ISO_CTRL    0x0000
#define REG_SYS_FUNC_EN     0x0002
#define REG_APS_FSMCO       0x0004
#define REG_SYS_CLKR        0x0008
#define REG_MCUFWDL         0x0080  /* MCU Firmware Download Control  */
#define REG_SYS_CFG         0x00F0

/* REG_SYS_FUNC_EN Bits */
#define FEN_USBA            BIT(2)
#define FEN_USBD            BIT(7)
#define FEN_CPUEN           BIT(9)
#define FEN_DCORE           BIT(10)
#define FEN_MCEN            BIT(11)

/* REG_APS_FSMCO Bits */
#define APFM_ONMAC          BIT(8)

/* REG_SYS_ISO_CTRL Bits */
#define ISO_MD2PP           BIT(0)
#define ISO_UA2USB          BIT(1)
#define ISO_UD2CORE         BIT(2)

/* REG_SYS_CFG Bit-Felder */
#define SYS_CFG_CHIP_VER_RTL_MASK  0xF000
#define SYS_CFG_CHIP_VER_RTL_SHIFT 12
#define SYS_CFG_VENDOR_ID_BIT      BIT(23)

/* REG_MCUFWDL Bits
 *
 * So laeuft der Firmware-Download-Automat im Chip:
 *
 *  Host schreibt MCUFWDL_EN=1    -> Chip bereitet Download-Modus vor
 *  Host schickt Firmware-Daten   -> Chip schreibt sie in interne RAM
 *  Host schreibt MCUFWDL_EN=0    -> Chip startet Checksum-Berechnung
 *  Host schreibt FWDL_CHKSUM_RPT -> Chip vergleicht Checksummen
 *  Chip setzt MCUFWDL_RDY=1      -> Firmware laeuft, Host kann weiter
 */
#define MCUFWDL_EN          BIT(0)  /* Download-Modus ein             */
#define MCUFWDL_RDY         BIT(1)  /* Firmware bereit (Chip setzt)   */
#define FWDL_CHKSUM_RPT     BIT(2)  /* Checksum-Check ausloesen       */
#define WINTINI_RDY         BIT(6)  /* WLAN-Init abgeschlossen        */

#define FW_PAGE_SIZE        2048    /* Firmware in 2KB-Seiten laden   */
#define FW_DL_MAX_RETRY     200     /* max. 200 * 10ms = 2s warten    */
#define FW_CTRL_CHUNK       64      /* max. Bytes pro Control Transfer */
#define FW_RAM_BASE         0x1000  /* Firmware-RAM-Startadresse       */

#define POWER_ON_MAX_RETRY  200
#define POWER_ON_POLL_MS    10

/*
 * Kurzer Timeout fuer Adress-Scans: 300ms statt 5000ms.
 * USB_CTRL_GET_TIMEOUT = 5000ms - das ist der Grund warum jeder
 * fehlgeschlagene Register-Read 5 Sekunden haengt!
 */
#define RTL_USB_PROBE_TIMEOUT  300

/* ------------------------------------------------------------------ *
 * RTW88 Firmware Header (48 Bytes)                                    *
 *                                                                     *
 * __packed ist PFLICHT: verhindert Alignment-Padding durch Compiler.  *
 * Ohne __packed wuerde z.B. nach u8 subindex ein 3-Byte-Luecke       *
 * eingefuegt (ARM bevorzugt 4-Byte-Alignment), was alle Offsets       *
 * danach verschiebt und die Header-Daten korrumpiert.                 *
 * ------------------------------------------------------------------ */
struct rtw_fw_hdr {
    __le16  signature;   /* 0x9501 fuer RTL8812AU                    */
    u8      category;
    u8      function;
    __le16  version;     /* Haupt-Versionsnummer                      */
    u8      subversion;
    u8      subindex;
    u32     rsvd;        /* offset  8 - reserviert                   */
    u32     rsvd1;       /* offset 12 - reserviert                   */
    u8      month;       /* offset 16 - Build-Monat (BCD)            */
    u8      date;        /* offset 17 - Build-Tag   (BCD)            */
    u8      hour;        /* offset 18 - Build-Stunde                 */
    u8      minute;      /* offset 19 - Build-Minute                 */
    __le32  ramcodesize; /* offset 20 - Groesse CPU-Code in Bytes    */
    __le32  rsvd2;       /* offset 24                                 */
    __le32  svnidx;      /* offset 28 - SVN Build-Index              */
    __le32  rsvd3;       /* offset 32                                 */
    __le32  rsvd4;       /* offset 36                                 */
    __le32  rsvd5;       /* offset 40                                 */
    __le32  rsvd6;       /* offset 44                                 */
} __packed;              /* Gesamt: 48 Bytes                         */

#define RTW_FW_SIGNATURE  0x9501
#define RTW_FW_HDR_SIZE   sizeof(struct rtw_fw_hdr)  /* = 48 Bytes */

/* ------------------------------------------------------------------ *
 * Geraetezustand                                                      *
 * ------------------------------------------------------------------ */
struct rtl8812au_dev {
    struct usb_device       *udev;
    struct usb_interface    *intf;
    const struct firmware   *fw;
    u8   bulk_out_ep;   /* erster Bulk-OUT-Endpoint (fuer FW-Upload)  */
    u8   bulk_in_ep;    /* erster Bulk-IN-Endpoint  (fuer RX-Daten)   */
};

/* ================================================================== *
 * USB Control Transfer Hilfsfunktionen                                *
 * ================================================================== */
static int usb_read_register(struct rtl8812au_dev *dev,
                              u16 addr, u16 len, void *val)
{
    int ret;
    ret = usb_control_msg(dev->udev,
                          usb_rcvctrlpipe(dev->udev, 0),
                          RTL_USB_CMD_READ,
                          USB_TYPE_VENDOR | USB_RECIP_DEVICE | USB_DIR_IN,
                          0, addr, val, len,
                          USB_CTRL_GET_TIMEOUT);
    if (ret < 0)
        dev_err(&dev->intf->dev,
                "Register-Lesen fehlgeschlagen: addr=0x%04x err=%d\n",
                addr, ret);
    return ret;
}

static int usb_write_register(struct rtl8812au_dev *dev,
                               u16 addr, u16 len, void *val)
{
    int ret;
    ret = usb_control_msg(dev->udev,
                          usb_sndctrlpipe(dev->udev, 0),
                          RTL_USB_CMD_WRITE,
                          USB_TYPE_VENDOR | USB_RECIP_DEVICE | USB_DIR_OUT,
                          0, addr, val, len,
                          USB_CTRL_SET_TIMEOUT);
    if (ret < 0)
        dev_err(&dev->intf->dev,
                "Register-Schreiben fehlgeschlagen: addr=0x%04x err=%d\n",
                addr, ret);
    return ret;
}

/* ================================================================== *
 * Schritt 4: Power-On Sequence                                        *
 * ================================================================== */
static int rtl8812au_power_on(struct rtl8812au_dev *dev)
{
    u8  *buf;
    u16  val16;
    int  ret, i;

    buf = kmalloc(4, GFP_KERNEL);
    if (!buf)
        return -ENOMEM;

    /* 4.1: USB-Analog-PHY einschalten */
    ret = usb_read_register(dev, REG_SYS_FUNC_EN, 2, buf);
    if (ret < 0) goto out;
    val16  = get_unaligned_le16(buf);
    val16 |= FEN_USBA;
    put_unaligned_le16(val16, buf);
    ret = usb_write_register(dev, REG_SYS_FUNC_EN, 2, buf);
    if (ret < 0) goto out;
    dev_info(&dev->intf->dev, "SYS_FUNC_EN: FEN_USBA gesetzt -> 0x%04x\n", val16);

    /* 4.2: Auto-Power-On-FSM ausloesen */
    ret = usb_read_register(dev, REG_APS_FSMCO, 2, buf);
    if (ret < 0) goto out;
    val16  = get_unaligned_le16(buf);
    val16 |= APFM_ONMAC;
    put_unaligned_le16(val16, buf);
    ret = usb_write_register(dev, REG_APS_FSMCO, 2, buf);
    if (ret < 0) goto out;
    dev_info(&dev->intf->dev, "APFM_ONMAC gesetzt - warte auf Power-On...\n");

    /* 4.3: Pollen bis APFM_ONMAC = 0 */
    for (i = 0; i < POWER_ON_MAX_RETRY; i++) {
        msleep(POWER_ON_POLL_MS);
        ret = usb_read_register(dev, REG_APS_FSMCO, 2, buf);
        if (ret < 0) goto out;
        val16 = get_unaligned_le16(buf);
        if (!(val16 & APFM_ONMAC)) {
            dev_info(&dev->intf->dev,
                     "Power-On FSM abgeschlossen nach %d ms\n",
                     (i + 1) * POWER_ON_POLL_MS);
            break;
        }
    }
    if (i == POWER_ON_MAX_RETRY) {
        ret = -ETIMEDOUT;
        goto out;
    }

    /* 4.4: Isolation MACTOP <-> Power-Domain aufheben */
    ret = usb_read_register(dev, REG_SYS_ISO_CTRL, 2, buf);
    if (ret < 0) goto out;
    val16  = get_unaligned_le16(buf);
    val16 &= ~ISO_MD2PP;
    put_unaligned_le16(val16, buf);
    ret = usb_write_register(dev, REG_SYS_ISO_CTRL, 2, buf);
    if (ret < 0) goto out;
    dev_info(&dev->intf->dev,
             "SYS_ISO_CTRL: ISO_MD2PP geloescht -> 0x%04x\n", val16);
    ret = 0;

out:
    kfree(buf);
    return ret;
}

/* ================================================================== *
 * Schritt 7a: Adress-Scan - wo liegt die Grenze?                      *
 *                                                                     *
 * Nicht alle Register-Adressen sind per USB erreichbar. Die           *
 * USB-Bridge im RTL8812AU mappt nur einen Teil des internen           *
 * Register-Busses direkt. Wir scannen mit kurzem Timeout (300ms       *
 * statt 5000ms) durch markante Adressen, um die Grenze zu finden.    *
 * ================================================================== */
static void rtl8812au_probe_regs(struct rtl8812au_dev *dev)
{
    /*
     * Adressen die wir abtasten: von den sicher-erreichbaren
     * Basis-Registern bis in den MAC-Bereich hinein.
     * Stride: wir verdoppeln den Abstand mit jeder Stufe (binary search).
     */
    static const u16 addrs[] = {
        0x0000, 0x0002, 0x0004, 0x0006,
        0x0008, 0x000c, 0x0010, 0x0020,
        0x0040, 0x0060, 0x0070, 0x007c,
        0x0080, 0x0082, 0x00f0, 0x0100,
        0x0200, 0x1000,
    };
    u8  *buf;
    u32  val;
    int  i, ret;

    buf = kmalloc(4, GFP_KERNEL);
    if (!buf)
        return;

    dev_info(&dev->intf->dev, "=== Adress-Scan (Timeout=%dms) ===\n",
             RTL_USB_PROBE_TIMEOUT);

    for (i = 0; i < ARRAY_SIZE(addrs); i++) {
        /*
         * usb_control_msg direkt mit kurzem Timeout aufrufen,
         * ohne Fehler-Logging (wir erwarten Timeouts bei gesperrten Adressen).
         */
        ret = usb_control_msg(dev->udev,
                              usb_rcvctrlpipe(dev->udev, 0),
                              RTL_USB_CMD_READ,
                              USB_TYPE_VENDOR | USB_RECIP_DEVICE | USB_DIR_IN,
                              0, addrs[i], buf, 4,
                              RTL_USB_PROBE_TIMEOUT);
        if (ret >= 0) {
            val = get_unaligned_le32(buf);
            dev_info(&dev->intf->dev,
                     "  [OK]     0x%04x = 0x%08x\n", addrs[i], val);
        } else {
            dev_info(&dev->intf->dev,
                     "  [BLOCK]  0x%04x  (err=%d)\n", addrs[i], ret);
        }
    }
    dev_info(&dev->intf->dev, "=== Adress-Scan Ende ===\n");

    kfree(buf);
}

/* ================================================================== *
 * Schritt 7b: Firmware per Control-Transfer in Chip-RAM schreiben     *
 *                                                                     *
 * Option B: statt REG_MCUFWDL schreiben wir die Firmware direkt      *
 * in den internen SRAM des Chips an Adresse 0x1000.                   *
 *                                                                     *
 * Warum Control Transfer statt Bulk?                                  *
 *   Bulk-Endpoints sind fuer Daten-Traffic nach Firmware-Start.       *
 *   Vor dem Firmware-Start ist nur der Control-Endpoint (EP0)         *
 *   aktiv - der USB-Enumeration-Code im ROM verwaltet ihn.            *
 *                                                                     *
 * Chunk-Groesse: 64 Bytes                                             *
 *   USB Full-Speed Control transfers: max 64 Bytes/Paket              *
 *   USB High-Speed Control transfers: max 64 Bytes/Paket (auch!)      *
 *   Der Chip inkrementiert intern die Schreib-Adresse automatisch.    *
 * ================================================================== */
static int rtl8812au_fw_upload_via_ctrl(struct rtl8812au_dev *dev)
{
    const u8 *code;
    u32       code_size;
    u8       *buf;
    u32       offset;
    u16       chunk_len;
    int       ret;

    if (!dev->fw)
        return -EINVAL;

    code      = dev->fw->data + RTW_FW_HDR_SIZE;
    code_size = dev->fw->size - RTW_FW_HDR_SIZE;

    buf = kmalloc(FW_CTRL_CHUNK, GFP_KERNEL);
    if (!buf)
        return -ENOMEM;

    dev_info(&dev->intf->dev,
             "Option B: lade %u Bytes via Control-Transfer nach 0x%04x\n",
             code_size, FW_RAM_BASE);

    for (offset = 0; offset < code_size; offset += FW_CTRL_CHUNK) {
        chunk_len = min_t(u32, code_size - offset, FW_CTRL_CHUNK);

        memcpy(buf, code + offset, chunk_len);

        /*
         * Adresse fuer den Chip-RAM-Schreibzugriff:
         *   wIndex = FW_RAM_BASE + offset
         *
         * Das ist derselbe Vendor-Request wie Register-Schreiben,
         * aber mit einer Adresse im RAM-Bereich (0x1000+).
         * Ob der USB-Bridge-ROM diese Adressen annimmt, werden
         * wir jetzt herausfinden.
         */
        ret = usb_control_msg(dev->udev,
                              usb_sndctrlpipe(dev->udev, 0),
                              RTL_USB_CMD_WRITE,
                              USB_TYPE_VENDOR | USB_RECIP_DEVICE | USB_DIR_OUT,
                              0,
                              (u16)(FW_RAM_BASE + offset),
                              buf,
                              chunk_len,
                              RTL_USB_PROBE_TIMEOUT);
        if (ret < 0) {
            dev_err(&dev->intf->dev,
                    "FW-Write bei offset=0x%04x (addr=0x%04x) err=%d\n",
                    offset, (u16)(FW_RAM_BASE + offset), ret);
            kfree(buf);
            return ret;
        }

        /* Fortschritt alle 4KB loggen */
        if ((offset % (64 * FW_CTRL_CHUNK)) == 0)
            dev_info(&dev->intf->dev,
                     "FW-Upload: %u/%u Bytes\n",
                     offset + chunk_len, code_size);
    }

    dev_info(&dev->intf->dev,
             "FW-Upload via Control-Transfer abgeschlossen (%u Bytes)\n",
             code_size);

    /*
     * Nach dem Upload: MCUFWDL-Register erneut pruefen.
     * Wenn die CPU jetzt laeuft, muss dieser Register antworten.
     */
    {
        u32 val32;
        ret = usb_control_msg(dev->udev,
                              usb_rcvctrlpipe(dev->udev, 0),
                              RTL_USB_CMD_READ,
                              USB_TYPE_VENDOR | USB_RECIP_DEVICE | USB_DIR_IN,
                              0, REG_MCUFWDL, buf, 4,
                              RTL_USB_PROBE_TIMEOUT);
        if (ret >= 0) {
            val32 = get_unaligned_le32(buf);
            dev_info(&dev->intf->dev,
                     "REG_MCUFWDL nach FW-Upload: 0x%08x  "
                     "(RDY=%d WINI=%d)\n",
                     val32,
                     (val32 & MCUFWDL_RDY)  ? 1 : 0,
                     (val32 & WINTINI_RDY)   ? 1 : 0);
        } else {
            dev_warn(&dev->intf->dev,
                     "REG_MCUFWDL nach Upload immer noch nicht lesbar\n");
        }
    }

    kfree(buf);
    return 0;
}

/* ================================================================== *
 * Schritt 7: MCU-Reset                                                *
 *                                                                     *
 * Problem aus Schritt 6: REG_MCUFWDL (0x0080) antwortet nicht.       *
 * Ursache: die eingebettete 8051-CPU ist zwar eingeschaltet           *
 * (FEN_CPUEN=1), aber sie laeuft bereits - eventuell noch im          *
 * ROM-Modus ohne gueltigen Code. Bevor wir Firmware hochladen         *
 * koennen, muessen wir die CPU hart resetten.                         *
 *                                                                     *
 * Ablauf:                                                             *
 *   FEN_CPUEN loeschen → CPU haelt an                                 *
 *   10ms warten        → CPU entleert interne Pipeline                *
 *   FEN_CPUEN setzen   → CPU startet neu, wartet auf Firmware         *
 *   → REG_MCUFWDL ist jetzt erreichbar                                *
 * ================================================================== */
static int rtl8812au_mcu_reset(struct rtl8812au_dev *dev)
{
    u8  *buf;
    u16  val16;
    u32  val32;
    int  ret;

    buf = kmalloc(4, GFP_KERNEL);
    if (!buf)
        return -ENOMEM;

    /* Pruefen: laeuft schon eine Firmware? Dann kein Reset noetig. */
    ret = usb_read_register(dev, REG_MCUFWDL, 4, buf);
    if (ret >= 0) {
        val32 = get_unaligned_le32(buf);
        dev_info(&dev->intf->dev,
                 "REG_MCUFWDL vor Reset: 0x%08x\n", val32);
        if (val32 & WINTINI_RDY) {
            dev_info(&dev->intf->dev,
                     "Firmware laeuft bereits (WINTINI_RDY=1) - kein Reset\n");
            kfree(buf);
            return 0;
        }
    } else {
        dev_info(&dev->intf->dev,
                 "REG_MCUFWDL noch nicht erreichbar - CPU-Reset wird ausgefuehrt\n");
    }

    /* 7.1: FEN_CPUEN loeschen → 8051-CPU stoppt sofort
     *
     * FEN_CPUEN ist Bit 9 in REG_SYS_FUNC_EN (2 Bytes bei 0x0002).
     * Read-Modify-Write: andere Bits (USBD, DCORE, MCEN) NICHT anfassen!
     */
    ret = usb_read_register(dev, REG_SYS_FUNC_EN, 2, buf);
    if (ret < 0) goto out;

    val16 = get_unaligned_le16(buf);
    dev_info(&dev->intf->dev,
             "SYS_FUNC_EN vor Reset: 0x%04x (FEN_CPUEN=%d)\n",
             val16, (val16 & FEN_CPUEN) ? 1 : 0);

    val16 &= ~FEN_CPUEN;    /* Bit 9 loeschen */
    put_unaligned_le16(val16, buf);
    ret = usb_write_register(dev, REG_SYS_FUNC_EN, 2, buf);
    if (ret < 0) goto out;
    dev_info(&dev->intf->dev,
             "FEN_CPUEN geloescht → 8051-CPU gestoppt  (0x%04x)\n", val16);

    /*
     * 10ms warten: die CPU braucht einige Taktzyklen um wirklich
     * zu stoppen. Waehrend sie haelt, werden interne Zustaende
     * (Programm-Counter, Stack, Register) zurueckgesetzt.
     */
    msleep(10);

    /* 7.2: FEN_CPUEN setzen → CPU startet, haelt an Boot-Adresse
     *
     * Nach dem erneuten Setzen springt die 8051-CPU an ihre
     * Reset-Adresse (0x0000). Dort liegt normalerweise der
     * Boot-ROM-Code, der auf ein "Firmware Ready"-Signal wartet.
     * In diesem Zustand ist REG_MCUFWDL schreibbar.
     */
    val16 |= FEN_CPUEN;     /* Bit 9 setzen */
    put_unaligned_le16(val16, buf);
    ret = usb_write_register(dev, REG_SYS_FUNC_EN, 2, buf);
    if (ret < 0) goto out;
    dev_info(&dev->intf->dev,
             "FEN_CPUEN gesetzt → 8051-CPU in Reset-Modus  (0x%04x)\n", val16);

    msleep(10);  /* warten bis CPU stabil im Reset-Zustand steht */

    /* 7.3: Adress-Scan nach Reset - zeigt ob sich etwas veraendert hat */
    rtl8812au_probe_regs(dev);
    ret = 0;

out:
    kfree(buf);
    return ret;
}

/* ================================================================== *
 * Schritt 5: Firmware laden                                           *
 * ================================================================== */
static int rtl8812au_load_firmware(struct rtl8812au_dev *dev)
{
    const struct firmware   *fw;
    const struct rtw_fw_hdr *hdr;
    u16  sig, ver;
    u32  code_size;
    int  ret;

    ret = request_firmware(&fw, RTL8812AU_FW_PATH, &dev->intf->dev);
    if (ret) {
        dev_err(&dev->intf->dev, "Firmware '%s' nicht gefunden: %d\n",
                RTL8812AU_FW_PATH, ret);
        return ret;
    }

    if (fw->size < RTW_FW_HDR_SIZE) {
        dev_err(&dev->intf->dev, "Firmware zu klein: %zu Bytes\n", fw->size);
        ret = -EINVAL;
        goto err_release;
    }

    hdr = (const struct rtw_fw_hdr *)fw->data;
    sig  = le16_to_cpu(hdr->signature);

    if (sig != RTW_FW_SIGNATURE) {
        dev_err(&dev->intf->dev,
                "Firmware Signatur falsch: 0x%04x (erwartet 0x%04x)\n",
                sig, RTW_FW_SIGNATURE);
        ret = -EINVAL;
        goto err_release;
    }

    /*
     * ramcodesize im Header ist in dieser Firmware-Variante 0.
     * Wir berechnen die Code-Groesse daher aus der Dateigroesse:
     *   Gesamt - Header = reiner CPU-Code
     */
    code_size = le32_to_cpu(hdr->ramcodesize);
    if (code_size == 0)
        code_size = fw->size - RTW_FW_HDR_SIZE;

    ver = le16_to_cpu(hdr->version);
    dev_info(&dev->intf->dev,
             "Firmware OK: Version %d.%d  SVN=%u  Code=%u Bytes\n",
             ver, hdr->subversion,
             le32_to_cpu(hdr->svnidx),
             code_size);
    dev_info(&dev->intf->dev,
             "Build: %02x.%02x %02x:%02x\n",
             hdr->date, hdr->month, hdr->hour, hdr->minute);

    dev->fw = fw;
    return 0;

err_release:
    release_firmware(fw);
    return ret;
}

/* ================================================================== *
 * Schritt 6a: USB-Endpoints entdecken                                 *
 *                                                                     *
 * Ein USB-Geraet beschreibt sich selbst per Descriptoren:             *
 *   Device → Configuration → Interface → Endpoint                    *
 *                                                                     *
 * struct usb_host_interface enthaelt alle Endpoints des aktiven       *
 * Altsettings. Wir iterieren durch sie und merken uns Bulk IN/OUT.    *
 * ================================================================== */
static int rtl8812au_find_endpoints(struct rtl8812au_dev *dev)
{
    struct usb_host_interface        *iface = dev->intf->cur_altsetting;
    struct usb_endpoint_descriptor   *ep;
    int i;

    dev_info(&dev->intf->dev,
             "Endpoints auf Interface %d (Altsetting %d): %d Stueck\n",
             iface->desc.bInterfaceNumber,
             iface->desc.bAlternateSetting,
             iface->desc.bNumEndpoints);

    for (i = 0; i < iface->desc.bNumEndpoints; i++) {
        ep = &iface->endpoint[i].desc;

        /*
         * bEndpointAddress kodiert Richtung + Nummer:
         *   Bit 7 = 1 → IN (Geraet→Host)
         *   Bit 7 = 0 → OUT (Host→Geraet)
         *   Bits 3:0  → Endpoint-Nummer
         *
         * bmAttributes Bits 1:0 kodieren den Transfer-Typ:
         *   00 = Control, 01 = Isochronous, 10 = Bulk, 11 = Interrupt
         */
        if (usb_endpoint_is_bulk_out(ep)) {
            dev_info(&dev->intf->dev,
                     "  Bulk OUT EP 0x%02x  MaxPacket=%d Bytes\n",
                     ep->bEndpointAddress,
                     le16_to_cpu(ep->wMaxPacketSize));
            if (!dev->bulk_out_ep)
                dev->bulk_out_ep = ep->bEndpointAddress;

        } else if (usb_endpoint_is_bulk_in(ep)) {
            dev_info(&dev->intf->dev,
                     "  Bulk IN  EP 0x%02x  MaxPacket=%d Bytes\n",
                     ep->bEndpointAddress,
                     le16_to_cpu(ep->wMaxPacketSize));
            if (!dev->bulk_in_ep)
                dev->bulk_in_ep = ep->bEndpointAddress;

        } else if (usb_endpoint_xfer_int(ep)) {
            dev_info(&dev->intf->dev,
                     "  Interrupt EP 0x%02x  Intervall=%d ms\n",
                     ep->bEndpointAddress,
                     ep->bInterval);
        }
    }

    if (!dev->bulk_out_ep) {
        dev_err(&dev->intf->dev, "Kein Bulk-OUT-Endpoint gefunden!\n");
        return -ENODEV;
    }

    dev_info(&dev->intf->dev,
             "Firmware-Upload nutzt Bulk OUT 0x%02x\n", dev->bulk_out_ep);
    return 0;
}

/*
 * Hinweis: rtl8812au_fw_download() (MCUFWDL + Bulk-Upload, Schritt 6)
 * wurde durch rtl8812au_fw_upload_via_ctrl() (Option B, Schritt 7) ersetzt,
 * da REG_MCUFWDL (0x0080) vor dem Firmware-Start nicht erreichbar ist.
 * Die Bulk-Upload-Variante bleibt als Referenz in git-History erhalten.
 */

/* ================================================================== *
 * Chip-Info lesen (nach Firmware-Upload)                              *
 * ================================================================== */
static void rtl8812au_read_chip_info(struct rtl8812au_dev *dev)
{
    u8  *buf;
    u32  val32;
    int  ret;

    buf = kmalloc(4, GFP_KERNEL);
    if (!buf)
        return;

    ret = usb_read_register(dev, REG_SYS_CFG, 4, buf);
    if (ret >= 0) {
        val32 = get_unaligned_le32(buf);
        dev_info(&dev->intf->dev, "REG_SYS_CFG = 0x%08x\n", val32);
        dev_info(&dev->intf->dev,
                 "  Chip-Version : 0x%x  Vendor: %s\n",
                 (val32 & SYS_CFG_CHIP_VER_RTL_MASK) >> SYS_CFG_CHIP_VER_RTL_SHIFT,
                 (val32 & SYS_CFG_VENDOR_ID_BIT) ? "OEM" : "Realtek");
    }

    kfree(buf);
}

/* ================================================================== *
 * USB-Treiber: probe / disconnect                                      *
 * ================================================================== */
static int rtl8812au_probe(struct usb_interface *intf,
                           const struct usb_device_id *id)
{
    struct usb_device    *udev = interface_to_usbdev(intf);
    struct rtl8812au_dev *dev;
    int ret;

    dev_info(&intf->dev, "RTL8812AU gefunden: VID=0x%04x PID=0x%04x\n",
             id->idVendor, id->idProduct);

    dev = kzalloc(sizeof(*dev), GFP_KERNEL);
    if (!dev)
        return -ENOMEM;

    dev->udev = usb_get_dev(udev);
    dev->intf = intf;
    usb_set_intfdata(intf, dev);

    /* Schritt 4: Power-On */
    ret = rtl8812au_power_on(dev);
    if (ret) {
        dev_err(&intf->dev, "Power-On fehlgeschlagen: %d\n", ret);
        goto err_free;
    }

    /* Schritt 7: MCU-Reset - 8051-CPU in definierten Ausgangszustand bringen */
    ret = rtl8812au_mcu_reset(dev);
    if (ret) {
        dev_err(&intf->dev, "MCU-Reset fehlgeschlagen: %d\n", ret);
        goto err_free;
    }

    /* Schritt 5: Firmware laden */
    ret = rtl8812au_load_firmware(dev);
    if (ret) {
        dev_err(&intf->dev, "Firmware-Laden fehlgeschlagen: %d\n", ret);
        goto err_free;
    }

    /* Schritt 6a: Endpoints entdecken */
    ret = rtl8812au_find_endpoints(dev);
    if (ret) {
        dev_err(&intf->dev, "Endpoint-Suche fehlgeschlagen: %d\n", ret);
        goto err_free;
    }

    /* Schritt 7b: Firmware per Control-Transfer in Chip-RAM laden (Option B) */
    ret = rtl8812au_fw_upload_via_ctrl(dev);
    if (ret)
        dev_warn(&intf->dev,
                 "FW-Upload via Control-Transfer fehlgeschlagen (%d)\n", ret);
    else
        rtl8812au_read_chip_info(dev);

    dev_info(&intf->dev, "RTL8812AU Treiber (Schritt 6: FW-Upload) geladen\n");
    return 0;

err_free:
    usb_put_dev(dev->udev);
    kfree(dev);
    return ret;
}

static void rtl8812au_disconnect(struct usb_interface *intf)
{
    struct rtl8812au_dev *dev = usb_get_intfdata(intf);

    usb_set_intfdata(intf, NULL);

    if (dev->fw)
        release_firmware(dev->fw);

    usb_put_dev(dev->udev);
    kfree(dev);

    dev_info(&intf->dev, "RTL8812AU entfernt\n");
}

static const struct usb_device_id rtl8812au_id_table[] = {
    { USB_DEVICE(RTL8812AU_VENDOR_ID, RTL8812AU_PRODUCT_ID) },
    { }
};
MODULE_DEVICE_TABLE(usb, rtl8812au_id_table);

static struct usb_driver rtl8812au_driver = {
    .name       = "rtl8812au_learning",
    .id_table   = rtl8812au_id_table,
    .probe      = rtl8812au_probe,
    .disconnect = rtl8812au_disconnect,
};

module_usb_driver(rtl8812au_driver);

MODULE_AUTHOR("Carsten");
MODULE_DESCRIPTION("RTL8812AU USB WLAN - Lern-Treiber Schritt 7: Adress-Scan + RAM-Upload");
MODULE_LICENSE("GPL");
