/* Zinitix BT532 touchscreen (Samsung SM-T110) - KMDF HID Multitouch lower filter under mshidkmdf.sys.

   Model: same as goyakeys (WinRT/drivers/common/hidmini.h). mshidkmdf.sys is the function driver and
   registers with hidclass.sys; this KMDF driver is a lower filter (WdfFdoInitSetFilter) that answers
   IOCTL_HID_* requests and queues 5-finger Touch Screen input reports (Usage Page 0x0D, Usage 0x04)
   plus the Contact Count Maximum feature report (Report ID 2).

   I2C: TWSI1 (0xD4010800, PXA "i2c-pxa" register layout), polled, 400 kHz; APBC TWSI1 clock register
   0xD4015060; GPIO87/88 are routed to TWSI1 by this driver. The addresses are fixed for the PXA986, so
   no ACPI resources are used. The INF binds to the I2C1 controller device (ACPI\MRVL0004), not to the
   touch device TCH0 (MRVL0005): TCH0 declares an I2cSerialBus connection on I2C1, and Windows never
   started it while I2C1 had no driver. goyatouch replaces goyai2c. Touch chip at 7-bit address 0x20,
   protocol from the 4.19 kernel drivers/input/touchscreen/zinitix.c (point mode 0, 5 fingers). A system
   thread polls GPIO94 (TSP_INT) every 10 ms.

   Status on screen (top right, see common\goyatrace.h), redrawn every second by a thread started in
   DriverEntry so that the desktop cannot paint over it:
     "5 <stage>"  00 driver loaded, 02 device added, 11 started (HID ready), 1F start failed
     "5 0 <x>"    result of the last chip initialisation (00000000 = OK, else NTSTATUS; FFFFFFFF = none yet)
     Once the chip runs: "5 0" = last non-zero point status (4 digits), read failures (2), sub_status of
     finger slot 0 (2); "5 1" = non-zero statuses seen (4), out-of-range fingers (1), HID reports sent (3).
     "5 1 <x>"    after a failed initialisation: 3 = both I2C lines high (idle) in the top digit (bit 28 SDA,
                  bit 29 SCL), APBC TWSI1 clock register in digits 3-4, I2C status register (ISR) in the low
                  4 digits; after the chip answered: non-zero statuses + HID reports sent.
*/
#define GOYA_TRACE_ID 5
#include "..\common\hidmini.h"

#define GT_TAG 'hcTG'

/* ---- hardware --------------------------------------------------------------------------------- */

#define TWSI1_PHYS      0xD4010800ULL
#define TWSI1_LEN       0x100
#define APBC_TWSI1_PHYS 0xD4015060ULL
#define MFPR_TWSI1_PHYS 0xD401E208ULL   /* MFPR GPIO87 (SCL), GPIO88 (SDA) */
#define MFPR_TWSI1_MASK 0x038F          /* from the vendor DT twsi1_pins (goyapinmux table) */
#define MFPR_TWSI1_VAL  0x028D          /* AF5 = TWSI1, drive/pull as in the DT */

#define I2C_IBMR   0x00             /* bus monitor: bit 0 SDA, bit 1 SCL (1 = high) */
#define I2C_IDBR   0x08
#define I2C_ICR    0x10
#define I2C_ISR    0x18
#define ICR_START  (1UL << 0)
#define ICR_STOP   (1UL << 1)
#define ICR_ACKNAK (1UL << 2)
#define ICR_TB     (1UL << 3)
#define ICR_MA     (1UL << 4)
#define ICR_SCLE   (1UL << 5)
#define ICR_IUE    (1UL << 6)
#define ICR_GCD    (1UL << 7)
#define ICR_UR     (1UL << 14)
#define ICR_FM     (1UL << 15)
#define ISR_ACKNAK (1UL << 1)
#define ISR_ALD    (1UL << 5)
#define ISR_ITE    (1UL << 6)
#define ISR_IRF    (1UL << 7)
#define ISR_BED    (1UL << 10)
#define APBC_APBCLK (1UL << 0)
#define APBC_FNCLK  (1UL << 1)
#define APBC_RST    (1UL << 2)
#define I2C_POLL_LOOPS 3000         /* x 10 us = 30 ms per byte */

#define Z_ADDR     0x20

/* panel / DT: touchscreen-size 600x1024, inverted-x, swapped-x-y => screen 1024 x 600 */
#define RAW_MAX_X 600
#define RAW_MAX_Y 1024
#define SCR_MAX_X (RAW_MAX_Y - 1)   /* 1023 */
#define SCR_MAX_Y (RAW_MAX_X - 1)   /* 599 */
#define NFINGERS  5
#define POLL_MS   10

#define Z_SWRESET        0x0000
#define Z_WAKEUP         0x0001
#define Z_CLEAR_INT      0x0003
#define Z_CALIBRATE      0x0006
#define Z_TOUCH_MODE     0x0010
#define Z_CHIP_REVISION  0x0011
#define Z_FW_VERSION     0x0012
#define Z_DATA_VERSION   0x0013
#define Z_FINGER_NUM     0x0015
#define Z_INIT_MODE      0x0019
#define Z_POINT_STATUS   0x0080
#define Z_BUTTON_NUM     0x00b0
#define Z_X_RES          0x00c0
#define Z_Y_RES          0x00c1
#define Z_INT_ENABLE     0x00f0
#define Z_PERIODIC_INT   0x00f1     /* periodical interrupt interval in scans (Samsung bt532_ts.c ESD) */
#define Z_ICON_STATUS    0x00aa
#define Z_VENDOR_ENABLE  0xc000
#define Z_PROGRAM_START  0xc001
#define Z_NVM_INIT       0xc002
#define Z_INTN_CLEAR     0xc004
#define Z_CHIP_CODE      0xcc00

#define BIT_PT_CNT_CHANGE (1u << 0)
#define BIT_DOWN          (1u << 1)
#define BIT_MOVE          (1u << 2)
#define BIT_UP            (1u << 3)
#define BIT_PT_EXIST      (1u << 11)
#define BIT_MUST_ZERO     (1u << 13)
#define BIT_ICON_EVENT    (1u << 15)
#define Z_BUTTONS         4        /* DT linux,keycodes: 4 entries (menu/back touch keys) */
#define ICON_MENU_BIT     0x02
#define ICON_BACK_BIT     0x04

/* touch interrupt line TSP_INT = GPIO94 (bank 2 bit 30), active low; used as "data ready" when polling */
#define GPIO_PHYS        0xD4019000ULL
#define GPIO94_BANK      0x008
#define GPIO94_BIT       (1UL << 30)
#define GPIO_GPLR        0x00
#define GPIO_GPDR        0x0C
#define GPIO_GPSR        0x18
#define GPIO_GPCR        0x24
#define GPIO_GSDR        0x54
#define GPIO_GCDR        0x60
/* TWSI1 pins as GPIOs for the bus recovery: GPIO87 = SCL, GPIO88 = SDA (bank 2, bits 23/24) */
#define GPIO_TWSI1_BANK  0x008
#define GPIO87_BIT       (1UL << 23)
#define GPIO88_BIT       (1UL << 24)
#define MFPR_GPIO94_PHYS 0xD401E224ULL
#define SUB_BIT_EXIST     0x01
/* ESD watchdog as in Samsung's bt532_ts.c: the chip raises an interrupt every 100 scans (~1 s) even
   without a touch; if it stays silent for 3 s it has locked up and is initialised again. */
#define Z_SCAN_HZ         100
#define WD_TICKS          (3000 / POLL_MS)     /* 3 s without an interrupt: ask the chip (probe) */
#define WD_LOCK_TICKS     (10000 / POLL_MS)    /* 10 s without the heartbeat it used to send: locked up */
#define Z_INT_MASK        (BIT_PT_CNT_CHANGE | BIT_DOWN | BIT_MOVE | BIT_UP | BIT_ICON_EVENT)
#define Z_RETRIES         8

/* ---- HID Multitouch report descriptor (5-finger parallel mode, Win8 Touch Screen) --------------- */

#define REPORT_ID_TOUCH     1
#define REPORT_ID_MAX_COUNT 2
#define REPORT_ID_CONSUMER  3
#define REPORT_ID_KEYBOARD  4
#define TOUCH_REPORT_LEN    (1 + NFINGERS * 6 + 1 + 2)  /* 34 bytes <= HIDMINI_MAX_REPORT (40) */

#define FINGER_COLLECTION \
    0x09, 0x22,                   /* Usage (Finger) */ \
    0xA1, 0x02,                   /* Collection (Logical) */ \
      0x09, 0x42,                 /*   Usage (Tip Switch) */ \
      0x15, 0x00,                 /*   Logical Minimum (0) */ \
      0x25, 0x01,                 /*   Logical Maximum (1) */ \
      0x75, 0x01,                 /*   Report Size (1) */ \
      0x95, 0x01,                 /*   Report Count (1) */ \
      0x81, 0x02,                 /*   Input (Data, Var, Abs) */ \
      0x09, 0x32,                 /*   Usage (In Range) */ \
      0x81, 0x02,                 /*   Input (Data, Var, Abs) */ \
      0x95, 0x06,                 /*   Report Count (6) */ \
      0x81, 0x03,                 /*   Input (Const, Var, Abs) - pad to byte */ \
      0x75, 0x08,                 /*   Report Size (8) */ \
      0x09, 0x51,                 /*   Usage (Contact Identifier) */ \
      0x95, 0x01,                 /*   Report Count (1) */ \
      0x25, 0x7F,                 /*   Logical Maximum (127) */ \
      0x81, 0x02,                 /*   Input (Data, Var, Abs) */ \
      0x05, 0x01,                 /*   Usage Page (Generic Desktop) */ \
      0x26, 0xFF, 0x03,           /*   Logical Maximum (1023) */ \
      0x75, 0x10,                 /*   Report Size (16) */ \
      0x55, 0x0E,                 /*   Unit Exponent (-2: 0.01 cm = 0.1 mm) */ \
      0x65, 0x11,                 /*   Unit (SI Linear: Centimeter) */ \
      0x09, 0x30,                 /*   Usage (X) */ \
      0x35, 0x00,                 /*   Physical Minimum (0) */ \
      0x46, 0x04, 0x06,           /*   Physical Maximum (1540 = 154.0 mm) */ \
      0x81, 0x02,                 /*   Input (Data, Var, Abs) */ \
      0x26, 0x57, 0x02,           /*   Logical Maximum (599) */ \
      0x46, 0x84, 0x03,           /*   Physical Maximum (900 = 90.0 mm) */ \
      0x09, 0x31,                 /*   Usage (Y) */ \
      0x81, 0x02,                 /*   Input (Data, Var, Abs) */ \
      0x05, 0x0D,                 /*   Usage Page (Digitizers) */ \
    0xC0                          /* End Collection (Logical) */

static const UCHAR gReportDesc[] = {
    0x05, 0x0D,                   /* Usage Page (Digitizers) */
    0x09, 0x04,                   /* Usage (Touch Screen) */
    0xA1, 0x01,                   /* Collection (Application) */
      0x85, REPORT_ID_TOUCH,      /*   Report ID (1) */
      FINGER_COLLECTION,
      FINGER_COLLECTION,
      FINGER_COLLECTION,
      FINGER_COLLECTION,
      FINGER_COLLECTION,
      0x55, 0x00,                 /*   Unit Exponent (0) */
      0x65, 0x00,                 /*   Unit (None) */
      0x45, 0x00,                 /*   Physical Maximum (0) */
      0x09, 0x54,                 /*   Usage (Contact Count) */
      0x95, 0x01,                 /*   Report Count (1) */
      0x75, 0x08,                 /*   Report Size (8) */
      0x25, NFINGERS,             /*   Logical Maximum (5) */
      0x81, 0x02,                 /*   Input (Data, Var, Abs) */
      0x09, 0x56,                 /*   Usage (Scan Time) */
      0x55, 0x0C,                 /*   Unit Exponent (-4: 100 us) */
      0x66, 0x01, 0x10,           /*   Unit (Seconds) */
      0x47, 0xFF, 0xFF, 0x00, 0x00, /* Physical Maximum (65535) */
      0x27, 0xFF, 0xFF, 0x00, 0x00, /* Logical Maximum (65535) */
      0x75, 0x10,                 /*   Report Size (16) */
      0x95, 0x01,                 /*   Report Count (1) */
      0x81, 0x02,                 /*   Input (Data, Var, Abs) */
      0x85, REPORT_ID_MAX_COUNT,  /*   Report ID (2) */
      0x55, 0x00,                 /*   Unit Exponent (0) */
      0x65, 0x00,                 /*   Unit (None) */
      0x45, 0x00,                 /*   Physical Maximum (0) */
      0x09, 0x55,                 /*   Usage (Contact Count Maximum) */
      0x75, 0x08,                 /*   Report Size (8) */
      0x95, 0x01,                 /*   Report Count (1) */
      0x25, NFINGERS,             /*   Logical Maximum (5) */
      0xB1, 0x02,                 /*   Feature (Data, Var, Abs) */
    0xC0,                         /* End Collection (Application) */

    /* Consumer Control: Back capacitive key -> AC Back (0x0224) */
    0x05, 0x0C,                   /* Usage Page (Consumer) */
    0x09, 0x01,                   /* Usage (Consumer Control) */
    0xA1, 0x01,                   /* Collection (Application) */
      0x85, REPORT_ID_CONSUMER,   /*   Report ID (3) */
      0x15, 0x00,                 /*   Logical Minimum (0) */
      0x25, 0x01,                 /*   Logical Maximum (1) */
      0x75, 0x01,                 /*   Report Size (1) */
      0x95, 0x01,                 /*   Report Count (1) */
      0x0A, 0x24, 0x02,           /*   Usage (AC Back) */
      0x81, 0x02,                 /*   Input (Data, Var, Abs) */
      0x75, 0x07,                 /*   Report Size (7) */
      0x95, 0x01,                 /*   Report Count (1) */
      0x81, 0x03,                 /*   Input (Const, Var, Abs) */
    0xC0,                         /* End Collection */

    /* Keyboard: Menu capacitive key -> Application / Context Menu (0x65) */
    0x05, 0x01,                   /* Usage Page (Generic Desktop) */
    0x09, 0x06,                   /* Usage (Keyboard) */
    0xA1, 0x01,                   /* Collection (Application) */
      0x85, REPORT_ID_KEYBOARD,   /*   Report ID (4) */
      0x05, 0x07,                 /*   Usage Page (Keyboard/Keypad) */
      0x19, 0xE0,                 /*   Usage Minimum (Left Control) */
      0x29, 0xE7,                 /*   Usage Maximum (Right GUI) */
      0x15, 0x00,                 /*   Logical Minimum (0) */
      0x25, 0x01,                 /*   Logical Maximum (1) */
      0x75, 0x01,                 /*   Report Size (1) */
      0x95, 0x08,                 /*   Report Count (8) */
      0x81, 0x02,                 /*   Input (Data, Var, Abs) */
      0x75, 0x08,                 /*   Report Size (8) */
      0x95, 0x01,                 /*   Report Count (1) */
      0x81, 0x03,                 /*   Input (Const, Var, Abs) */
      0x75, 0x08,                 /*   Report Size (8) */
      0x95, 0x06,                 /*   Report Count (6) */
      0x15, 0x00,                 /*   Logical Minimum (0) */
      0x25, 0x65,                 /*   Logical Maximum (101) */
      0x05, 0x07,                 /*   Usage Page (Keyboard/Keypad) */
      0x19, 0x00,                 /*   Usage Minimum (0) */
      0x29, 0x65,                 /*   Usage Maximum (101) */
      0x81, 0x00,                 /*   Input (Data, Array) */
    0xC0                          /* End Collection */
};

typedef struct _GOYA_TOUCH {
    WDFDEVICE      Device;
    PUCHAR         Twsi;            /* mapped TWSI1 */
    PULONG         Clock;           /* mapped APBC TWSI1 clock register */
    PKTHREAD       Thread;
    KEVENT         StopEvent;
    BOOLEAN        Initialized;
    BOOLEAN        AnyDown;         /* at least one finger currently down */
    BOOLEAN        LastMenu;        /* last capacitive Menu key state */
    BOOLEAN        LastBack;        /* last capacitive Back key state */
    BOOLEAN        WasDown[NFINGERS];
    USHORT         LastX[NFINGERS];
    USHORT         LastY[NFINGERS];
    ULONG          InitTries;
    ULONG          Tick;            /* time since the poll thread started, in POLL_MS units */
    ULONG          NextInit;        /* Tick at which the next init try is due */
    ULONG          LastAlive;       /* Tick of the last sign of life from the chip */
    ULONG          LastProbe;       /* Tick of the last register probe by the watchdog */
    BOOLEAN        HbSeen;          /* the chip sent its periodic (heartbeat) interrupt since the last init */
    ULONG          ReadFailRun;     /* status reads in a row that failed with INT low */
} GOYA_TOUCH, *PGOYA_TOUCH;
WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(GOYA_TOUCH, GetTouch)

/* status shown by the heartbeat thread */
static volatile ULONG gStage, gInit = 0xFFFFFFFF, gInfo, gChip, gReports;
static volatile ULONG gLastStatus, gLastSub, gReadFails, gNonZero, gRejected;
static volatile ULONG gPolls, gRaw4, gReadback, gIntInfo, gIntLow, gWatchdog;
static PUCHAR gGpio;                 /* mapped GPIO block (read-only use + GCDR) */
static volatile ULONG gClkDiag, gRecDiag, gClkLost;
static PULONG gClk;
#define NAK_CYCLE        4
#define CYCLE_GAP_TICKS  (30000 / POLL_MS)     /* at most one request per 30 s */
static PKEVENT gPwrEv;
static HANDLE gPwrEvH;
static volatile ULONG gPwr;
static ULONG gNakRun, gPwrTick, gNextEvOpen;
static BOOLEAN gPwrPending;

static VOID TraceExtra(ULONG N, ULONG Value)
{
    PULONG fb = GtFb();
    ULONG y = 8 + (7 + 7 * 2 + (N - 2)) * 6 * GT_SCALE, x = GT_FB_W - 2 * 12 * 4 * GT_SCALE;
    if (fb == NULL) return;
    x = GtHex(fb, x, y, GOYA_TRACE_ID, 1, 0x00FFFFFF, 0x00202020);
    x = GtHex(fb, x, y, N, 1, 0x00808080, 0x00202020);
    GtHex(fb, x, y, Value, 8, 0x0000FFFF, 0x00202020);
}

static ULONG gLogLines, gLostTick, gLostRun;
#define TLOG(E, fmt, ...) do { if (gLogLines < 300) { gLogLines++; \
    DbgPrint("goyatouch: %u.%02u s " fmt "\n", (E)->Tick / (1000 / POLL_MS), (E)->Tick % (1000 / POLL_MS) * POLL_MS / 10, __VA_ARGS__); } } while (0)

static BOOLEAN gChipOk;
static KEVENT gHbStop;
static PKTHREAD gHbThread;

static VOID HeartbeatThread(PVOID Context)
{
    LARGE_INTEGER t;
    UNREFERENCED_PARAMETER(Context);
    t.QuadPart = -10000000LL;               /* 1 s */
    do {
        GoyaTraceStep(gStage);
        if (!gChipOk) {
            GoyaTraceValue(0, gInit);
            GoyaTraceValue(1, gInfo);
        } else {
            GoyaTraceValue(0, (gInit != 0) ? gInit : ((gLastStatus << 16) | ((gReadFails & 0xFF) << 8) | (gLastSub & 0xFF)));
            GoyaTraceValue(1, ((gNonZero & 0xFFFF) << 16) | ((gRejected & 0xF) << 12) | (gReports & 0xFFF));
        }
        TraceExtra(2, gPolls);
        TraceExtra(3, gReadback);
        if (gGpio != NULL) {
            ULONG lvl = READ_REGISTER_ULONG((PULONG)(gGpio + GPIO94_BANK + GPIO_GPLR));
            ULONG dir = READ_REGISTER_ULONG((PULONG)(gGpio + GPIO94_BANK + GPIO_GPDR));
            gIntInfo = (gIntInfo & 0xFFFF0000) | ((dir & GPIO94_BIT) ? 0x10 : 0) | ((lvl & GPIO94_BIT) ? 1 : 0);
        }
        TraceExtra(4, gIntInfo);
        TraceExtra(5, gRaw4);
        TraceExtra(6, gIntLow);
        TraceExtra(7, gWatchdog);
        TraceExtra(8, gClkDiag);
        TraceExtra(9, gRecDiag);
        TraceExtra(10, gClk != NULL ? ((READ_REGISTER_ULONG(gClk) & 0xFF) << 24) | (gClkLost & 0xFFFFFF) : 0xEEEEEEEE);
        TraceExtra(11, gPwrEv != NULL ? (gPwr & 0xFFFF0000) | (gNakRun & 0xFFFF) : 0xEEEEEEEE);
    } while (KeWaitForSingleObject(&gHbStop, Executive, KernelMode, FALSE, &t) == STATUS_TIMEOUT);
    PsTerminateSystemThread(STATUS_SUCCESS);
}

static ULONG Rd(GOYA_TOUCH *E, ULONG Off) { return READ_REGISTER_ULONG((PULONG)(E->Twsi + Off)); }
static VOID  Wr(GOYA_TOUCH *E, ULONG Off, ULONG V) { WRITE_REGISTER_ULONG((PULONG)(E->Twsi + Off), V); }

static VOID SleepMs(ULONG Ms)
{
    LARGE_INTEGER t;
    t.QuadPart = -10000LL * Ms;
    KeDelayExecutionThread(KernelMode, FALSE, &t);
}

/* ---- polled PXA I2C master (same sequences as goyai2c / Linux i2c-pxa) --------------------- */

static VOID I2cReset(GOYA_TOUCH *E)
{
    if (E->Clock != NULL) {
        ULONG v = READ_REGISTER_ULONG(E->Clock);
        if ((v & (APBC_APBCLK | APBC_FNCLK | APBC_RST)) != (APBC_APBCLK | APBC_FNCLK)) {
            WRITE_REGISTER_ULONG(E->Clock, (v & ~APBC_RST) | APBC_APBCLK | APBC_FNCLK);
            KeStallExecutionProcessor(10);
            gClkDiag = ((v & 0xFF) << 24) | ((READ_REGISTER_ULONG(E->Clock) & 0xFF) << 16) | ((gClkDiag + 1) & 0xFFFF);
        }
    }
    Wr(E, I2C_ICR, ICR_UR);
    Wr(E, I2C_ISR, 0x7FF);
    Wr(E, I2C_ICR, 0);
    Wr(E, I2C_ICR, ICR_GCD | ICR_SCLE | ICR_FM);
    Wr(E, I2C_ICR, Rd(E, I2C_ICR) | ICR_IUE);
    KeStallExecutionProcessor(100);
}

static volatile ULONG gLastIsr, gLastIbmr;

static NTSTATUS I2cWait(GOYA_TOUCH *E, ULONG Bit)
{
    ULONG n;
    for (n = 0; n < I2C_POLL_LOOPS; n++) {
        ULONG isr = Rd(E, I2C_ISR);
        if (isr & (ISR_BED | ISR_ALD)) {
            gLastIsr = isr;
            Wr(E, I2C_ISR, ISR_BED | ISR_ALD);
            return ((isr & ISR_BED) && (isr & ISR_ACKNAK) && !(isr & ISR_ALD)) ? STATUS_NO_SUCH_DEVICE : STATUS_IO_DEVICE_ERROR;
        }
        if (isr & Bit) { Wr(E, I2C_ISR, Bit); return STATUS_SUCCESS; }
        KeStallExecutionProcessor(10);
    }
    gLastIsr = Rd(E, I2C_ISR);
    return STATUS_IO_TIMEOUT;
}

static NTSTATUS I2cTx(GOYA_TOUCH *E, UCHAR Data, ULONG Flags)
{
    NTSTATUS st;
    Wr(E, I2C_IDBR, Data);
    Wr(E, I2C_ICR, (Rd(E, I2C_ICR) & ~(ICR_START | ICR_STOP | ICR_ACKNAK | ICR_TB)) | Flags | ICR_TB | ICR_IUE | ICR_SCLE);
    st = I2cWait(E, ISR_ITE);
    if (NT_SUCCESS(st) && (Rd(E, I2C_ISR) & ISR_ACKNAK)) st = STATUS_NO_SUCH_DEVICE;
    return st;
}

static NTSTATUS I2cRx(GOYA_TOUCH *E, PUCHAR Data, BOOLEAN Last)
{
    NTSTATUS st;
    ULONG f = ICR_TB | ICR_IUE | ICR_SCLE | (Last ? (ICR_ACKNAK | ICR_STOP) : 0);
    Wr(E, I2C_ICR, (Rd(E, I2C_ICR) & ~(ICR_START | ICR_STOP | ICR_ACKNAK | ICR_TB)) | f);
    st = I2cWait(E, ISR_IRF);
    if (NT_SUCCESS(st)) *Data = (UCHAR)Rd(E, I2C_IDBR);
    return st;
}

static VOID I2cHardReset(GOYA_TOUCH *E)
{
    if (E->Clock != NULL) {
        ULONG v = READ_REGISTER_ULONG(E->Clock) & ~(APBC_APBCLK | APBC_FNCLK | APBC_RST);
        WRITE_REGISTER_ULONG(E->Clock, v | APBC_APBCLK | APBC_FNCLK | APBC_RST);
        KeStallExecutionProcessor(20);
        WRITE_REGISTER_ULONG(E->Clock, v | APBC_APBCLK | APBC_FNCLK);
        KeStallExecutionProcessor(20);
    }
}

static ULONG GpioLevels(VOID)
{
    ULONG l = READ_REGISTER_ULONG((PULONG)(gGpio + GPIO_TWSI1_BANK + GPIO_GPLR));
    return ((l & GPIO88_BIT) ? 2 : 0) | ((l & GPIO87_BIT) ? 1 : 0);
}

static VOID GpioLine(ULONG Bit, BOOLEAN High)
{
    PUCHAR b = gGpio + GPIO_TWSI1_BANK;
    if (High) {
        WRITE_REGISTER_ULONG((PULONG)(b + GPIO_GCDR), Bit);
    } else {
        WRITE_REGISTER_ULONG((PULONG)(b + GPIO_GPCR), Bit);
        WRITE_REGISTER_ULONG((PULONG)(b + GPIO_GSDR), Bit);
    }
    KeStallExecutionProcessor(5);
}

static VOID I2cBusRecover(VOID)
{
    PHYSICAL_ADDRESS pa;
    PULONG m;
    ULONG a, b, before, n = 0;

    if (gGpio == NULL) return;
    pa.QuadPart = MFPR_TWSI1_PHYS;
    m = (PULONG)MmMapIoSpace(pa, 8, MmNonCached);
    if (m == NULL) return;
    a = READ_REGISTER_ULONG(&m[0]);
    b = READ_REGISTER_ULONG(&m[1]);
    GpioLine(GPIO87_BIT, TRUE);
    GpioLine(GPIO88_BIT, TRUE);
    WRITE_REGISTER_ULONG(&m[0], a & ~7UL);
    WRITE_REGISTER_ULONG(&m[1], b & ~7UL);
    KeStallExecutionProcessor(10);
    before = GpioLevels();
    while (n < 9 && !(GpioLevels() & 2)) {
        GpioLine(GPIO87_BIT, FALSE);
        GpioLine(GPIO87_BIT, TRUE);
        n++;
    }
    GpioLine(GPIO88_BIT, FALSE);
    GpioLine(GPIO87_BIT, TRUE);
    GpioLine(GPIO88_BIT, TRUE);
    gRecDiag = ((gRecDiag + 0x10000) & 0xFFFF0000) | (n << 8) | (before << 4) | GpioLevels();
    WRITE_REGISTER_ULONG(&m[0], a);
    WRITE_REGISTER_ULONG(&m[1], b);
    MmUnmapIoSpace(m, 8);
}

static VOID I2cRecover(GOYA_TOUCH *E)
{
    Wr(E, I2C_ICR, (Rd(E, I2C_ICR) & ~(ICR_START | ICR_TB | ICR_ACKNAK)) | ICR_STOP | ICR_MA);
    KeStallExecutionProcessor(50);
    I2cReset(E);
}

static NTSTATUS I2cWrite(GOYA_TOUCH *E, const UCHAR *Buf, ULONG Len)
{
    NTSTATUS st;
    ULONG i;
    gLastIbmr = Rd(E, I2C_IBMR);
    st = I2cTx(E, (UCHAR)(Z_ADDR << 1), ICR_START);
    for (i = 0; NT_SUCCESS(st) && i < Len; i++) {
        st = I2cTx(E, Buf[i], (i == Len - 1) ? ICR_STOP : 0);
    }
    if (!NT_SUCCESS(st)) I2cRecover(E);
    return st;
}

static NTSTATUS I2cRead(GOYA_TOUCH *E, PUCHAR Buf, ULONG Len)
{
    NTSTATUS st = I2cTx(E, (UCHAR)((Z_ADDR << 1) | 1), ICR_START);
    ULONG i;
    for (i = 0; NT_SUCCESS(st) && i < Len; i++) {
        st = I2cRx(E, &Buf[i], (BOOLEAN)(i == Len - 1));
    }
    if (!NT_SUCCESS(st)) I2cRecover(E);
    return st;
}

/* ---- Zinitix protocol --------------------------------------------------------------------- */

static NTSTATUS ZSend(GOYA_TOUCH *E, const UCHAR *d, ULONG len)
{
    NTSTATUS st = STATUS_UNSUCCESSFUL;
    int i;
    for (i = 0; i < Z_RETRIES; i++) {
        st = I2cWrite(E, d, len);
        if (NT_SUCCESS(st)) return st;
        KeStallExecutionProcessor(1000);
    }
    return st;
}

static NTSTATUS ZReadData(GOYA_TOUCH *E, USHORT reg, PUCHAR out, ULONG len)
{
    UCHAR r[2];
    NTSTATUS st;
    r[0] = (UCHAR)reg; r[1] = (UCHAR)(reg >> 8);
    st = ZSend(E, r, 2);                     /* a combined transfer does not work with this chip */
    if (!NT_SUCCESS(st)) return st;
    KeStallExecutionProcessor(50);
    st = I2cRead(E, out, len);
    KeStallExecutionProcessor(15);
    return st;
}

static NTSTATUS ZReadU16(GOYA_TOUCH *E, USHORT reg, USHORT *v)
{
    UCHAR b[2];
    NTSTATUS st = ZReadData(E, reg, b, 2);
    if (NT_SUCCESS(st)) *v = (USHORT)(b[0] | (b[1] << 8));
    return st;
}

static NTSTATUS ZWriteU16(GOYA_TOUCH *E, USHORT reg, USHORT val)
{
    UCHAR p[4];
    NTSTATUS st;
    p[0] = (UCHAR)reg; p[1] = (UCHAR)(reg >> 8); p[2] = (UCHAR)val; p[3] = (UCHAR)(val >> 8);
    st = ZSend(E, p, 4);
    KeStallExecutionProcessor(15);
    return st;
}

static NTSTATUS ZCmd(GOYA_TOUCH *E, USHORT reg)
{
    UCHAR p[2];
    NTSTATUS st;
    p[0] = (UCHAR)reg; p[1] = (UCHAR)(reg >> 8);
    st = ZSend(E, p, 2);
    KeStallExecutionProcessor(15);
    return st;
}

#define CHK(x) do { st = (x); if (!NT_SUCCESS(st)) return st; } while (0)

/* zinitix_start() + power-on sequence + zinitix_init_touch() for the BT532 (mode 0) */
static NTSTATUS ZInitChip(GOYA_TOUCH *E)
{
    NTSTATUS st;
    USHORT chip_code = 0, rev = 0, fw = 0, dv = 0;
    int i;

    I2cReset(E);
    SleepMs(15);
    ZCmd(E, Z_WAKEUP);
    SleepMs(20);

    CHK(ZWriteU16(E, Z_VENDOR_ENABLE, 1));
    CHK(ZReadU16(E, Z_CHIP_CODE, &chip_code));
    CHK(ZCmd(E, Z_INTN_CLEAR));
    CHK(ZWriteU16(E, Z_NVM_INIT, 1));
    SleepMs(2);
    CHK(ZWriteU16(E, Z_PROGRAM_START, 1));
    SleepMs(20);

    CHK(ZCmd(E, Z_SWRESET));
    SleepMs(15);
    CHK(ZReadU16(E, Z_CHIP_REVISION, &rev));
    CHK(ZReadU16(E, Z_FW_VERSION, &fw));
    CHK(ZReadU16(E, Z_DATA_VERSION, &dv));
    gChip = chip_code;
    gChipOk = TRUE;

    CHK(ZWriteU16(E, Z_INT_ENABLE, 0));
    CHK(ZCmd(E, Z_SWRESET));
    SleepMs(15);
    /* exactly what the vendor driver writes: touchscreen-size 600 x 1024 -> max 599 / 1023, 4 keys */
    CHK(ZWriteU16(E, Z_X_RES, RAW_MAX_X - 1));
    CHK(ZWriteU16(E, Z_Y_RES, RAW_MAX_Y - 1));
    CHK(ZWriteU16(E, Z_BUTTON_NUM, Z_BUTTONS));
    CHK(ZWriteU16(E, Z_FINGER_NUM, NFINGERS));
    CHK(ZWriteU16(E, Z_INIT_MODE, 0));
    CHK(ZWriteU16(E, Z_TOUCH_MODE, 0));
    CHK(ZCmd(E, Z_CALIBRATE));
    CHK(ZWriteU16(E, Z_INT_ENABLE, Z_INT_MASK));
    for (i = 0; i < 10; i++) { ZCmd(E, Z_CLEAR_INT); KeStallExecutionProcessor(15); }
    CHK(ZWriteU16(E, Z_PERIODIC_INT, Z_SCAN_HZ));          /* heartbeat interrupt ~1 s, for the watchdog */
    {
        USHORT ie = 0, tm = 0;
        ZReadU16(E, Z_INT_ENABLE, &ie);
        ZReadU16(E, Z_TOUCH_MODE, &tm);
        gReadback = ((ULONG)ie << 16) | tm;
    }
    return STATUS_SUCCESS;
}

/* ---- HID multitouch reporting ----------------------------------------------------------------- */

static VOID EmitReport(GOYA_TOUCH *E, const BOOLEAN *NowDown, const USHORT *CurX, const USHORT *CurY)
{
    UCHAR rep[TOUCH_REPORT_LEN];
    UCHAR count = 0;
    BOOLEAN anyDown = FALSE;
    int i;

    RtlZeroMemory(rep, sizeof(rep));
    rep[0] = REPORT_ID_TOUCH;

    for (i = 0; i < NFINGERS; i++) {
        UCHAR *slot;
        USHORT x, y;
        BOOLEAN tip;

        if (NowDown[i]) {
            tip = TRUE;
            x = CurX[i];
            y = CurY[i];
            E->LastX[i] = x;
            E->LastY[i] = y;
            E->WasDown[i] = TRUE;
            anyDown = TRUE;
        } else if (E->WasDown[i]) {
            tip = FALSE;
            x = E->LastX[i];
            y = E->LastY[i];
            E->WasDown[i] = FALSE;
        } else {
            continue;
        }

        slot = rep + 1 + count * 6;
        slot[0] = tip ? 0x03 : 0x00;        /* Tip Switch | In Range */
        slot[1] = (UCHAR)i;                 /* Contact Identifier */
        slot[2] = (UCHAR)(x & 0xFF);
        slot[3] = (UCHAR)(x >> 8);
        slot[4] = (UCHAR)(y & 0xFF);
        slot[5] = (UCHAR)(y >> 8);
        count++;
    }

    E->AnyDown = anyDown;
    if (count > 0) {
        USHORT scan = (USHORT)((KeQueryInterruptTime() >> 10) & 0xFFFF);
        rep[1 + NFINGERS * 6] = count;
        rep[2 + NFINGERS * 6] = (UCHAR)(scan & 0xFF);
        rep[3 + NFINGERS * 6] = (UCHAR)(scan >> 8);
        HidMiniReport(E->Device, rep, sizeof(rep));
        gReports++;
    }
}

static VOID ReportKeys(GOYA_TOUCH *E, BOOLEAN Menu, BOOLEAN Back)
{
    if (Back != E->LastBack) {
        UCHAR r[2];
        r[0] = REPORT_ID_CONSUMER;
        r[1] = Back ? 0x01 : 0x00;
        HidMiniReport(E->Device, r, sizeof(r));
        E->LastBack = Back;
    }
    if (Menu != E->LastMenu) {
        UCHAR r[9];
        RtlZeroMemory(r, sizeof(r));
        r[0] = REPORT_ID_KEYBOARD;
        r[3] = Menu ? 0x65 : 0x00;          /* Keyboard Application (VK_APPS) */
        HidMiniReport(E->Device, r, sizeof(r));
        E->LastMenu = Menu;
    }
}

static VOID ReleaseAllFingers(GOYA_TOUCH *E)
{
    BOOLEAN none[NFINGERS] = { FALSE };
    EmitReport(E, none, NULL, NULL);
    ReportKeys(E, FALSE, FALSE);
}

static NTSTATUS TouchGetFeature(PVOID Ctx, UCHAR ReportId, PUCHAR Buf, ULONG Len, PULONG Written)
{
    UNREFERENCED_PARAMETER(Ctx);
    if (ReportId != REPORT_ID_MAX_COUNT) return STATUS_INVALID_PARAMETER;
    if (Len < 2) return STATUS_BUFFER_TOO_SMALL;
    Buf[0] = REPORT_ID_MAX_COUNT;
    Buf[1] = NFINGERS;
    *Written = 2;
    return STATUS_SUCCESS;
}

/* ---- polling ---------------------------------------------------------------------------------- */

static VOID PollOnce(GOYA_TOUCH *E)
{
    UCHAR raw[4 + 6 * NFINGERS];
    USHORT status;
    BOOLEAN intLow;
    BOOLEAN nowDown[NFINGERS] = { FALSE };
    USHORT curX[NFINGERS] = { 0 }, curY[NFINGERS] = { 0 };
    int i;

    gPolls++;
    if (gClkLost == 0 && E->Clock != NULL &&
        (READ_REGISTER_ULONG(E->Clock) & (APBC_APBCLK | APBC_FNCLK | APBC_RST)) != (APBC_APBCLK | APBC_FNCLK)) {
        gClkLost = gPolls;
    }
    intLow = (BOOLEAN)(gGpio != NULL && !(READ_REGISTER_ULONG((PULONG)(gGpio + GPIO94_BANK + GPIO_GPLR)) & GPIO94_BIT));
    if (intLow) gIntLow++;
    if (gGpio != NULL && !intLow) return;
    {
        NTSTATUS rs = ZReadData(E, Z_POINT_STATUS, raw, sizeof(raw));
        if (!NT_SUCCESS(rs)) {
            TLOG(E, "status read failed %08x (ISR %04x, lines %u), %u in a row, last interrupt %u ticks ago, finger %s%s",
                 (ULONG)rs, gLastIsr & 0xFFFF, gLastIbmr & 3, E->ReadFailRun + 1, E->Tick - E->LastAlive,
                 E->AnyDown ? "down" : "up", E->ReadFailRun + 1 >= 3 ? " - re-init" : "");
            if (++E->ReadFailRun < 3) return;
            E->ReadFailRun = 0;
            gLostTick = E->Tick;
            gReadFails++;
            gWatchdog = (gWatchdog & 0xFFFF8000) | ((gWatchdog + 1) & 0x7FFF);
            ReleaseAllFingers(E);
            E->Initialized = FALSE;
            E->InitTries = 0;
            return;
        }
    }
    E->ReadFailRun = 0;
    status = (USHORT)(raw[0] | (raw[1] << 8));
    if (intLow || status != 0) E->LastAlive = E->Tick;
    gRaw4 = ((ULONG)raw[0] << 24) | ((ULONG)raw[1] << 16) | ((ULONG)raw[2] << 8) | raw[3];
    if (status == 0) {
        if (intLow) { E->HbSeen = TRUE; gWatchdog |= 0x8000; }
        if (intLow) ZCmd(E, Z_CLEAR_INT);
        return;
    }
    gNonZero++;
    gLastStatus = status;
    gLastSub = raw[4 + 5];
    if (status == 0xFFFF || (status & BIT_MUST_ZERO)) { ZCmd(E, Z_CLEAR_INT); return; }
    if (status & BIT_ICON_EVENT) {
        USHORT icon = 0;
        if (NT_SUCCESS(ZReadU16(E, Z_ICON_STATUS, &icon))) {
            ReportKeys(E, (BOOLEAN)((icon & ICON_MENU_BIT) != 0), (BOOLEAN)((icon & ICON_BACK_BIT) != 0));
        }
    }

    if (status & BIT_PT_EXIST) {
        for (i = 0; i < NFINGERS; i++) {
            const UCHAR *p = raw + 4 + i * 6;
            USHORT rx = (USHORT)(p[0] | (p[1] << 8)), ry = (USHORT)(p[2] | (p[3] << 8));
            if (!(p[5] & SUB_BIT_EXIST)) continue;
            if (rx > RAW_MAX_X - 1 || ry > RAW_MAX_Y - 1) { gRejected++; continue; }
            /* DT inverted-x, swapped-x-y: screen x = raw y (0..1023), screen y = 599 - raw x (0..599) */
            nowDown[i] = TRUE;
            curX[i] = ry;
            curY[i] = (USHORT)(SCR_MAX_Y - rx);
        }
    }
    ZCmd(E, Z_CLEAR_INT);
    EmitReport(E, nowDown, curX, curY);
}

static VOID PowerEventOpen(VOID)
{
    UNICODE_STRING n;
    RtlInitUnicodeString(&n, L"\\BaseNamedObjects\\GoyaTouchPowerCycle");
    gPwrEv = IoCreateNotificationEvent(&n, &gPwrEvH);
    if (gPwrEv != NULL) { KeClearEvent(gPwrEv); DbgPrint("goyatouch: GoyaTouchPowerCycle event open\n"); }
}

static VOID PowerCycleCheck(GOYA_TOUCH *E, NTSTATUS st, ULONG Tick)
{
    if (gPwrPending && !KeReadStateEvent(gPwrEv)) {
        gPwrPending = FALSE;
        gPwr += 0x10000;
        TLOG(E, "goyabatt power-cycled the supply (%u)", (gPwr >> 16) & 0xFF);
        E->InitTries = 0;
        E->NextInit = Tick;
    }
    if (st != STATUS_NO_SUCH_DEVICE) { gNakRun = 0; return; }
    gNakRun++;
    if (gPwrEv != NULL && !gPwrPending && gNakRun >= NAK_CYCLE &&
        (gPwrTick == 0 || Tick - gPwrTick > CYCLE_GAP_TICKS)) {
        gPwrTick = Tick ? Tick : 1;
        gPwrPending = TRUE;
        gPwr += 0x1000000;
        TLOG(E, "%u NAKs in a row: asking goyabatt for a power cycle", gNakRun);
        KeSetEvent(gPwrEv, IO_NO_INCREMENT, FALSE);
    }
}

static VOID PollStep(GOYA_TOUCH *E, ULONG Tick)
{
    E->Tick = Tick;
    if (gPwrEv == NULL && (LONG)(Tick - gNextEvOpen) >= 0) { gNextEvOpen = Tick + 5000 / POLL_MS; PowerEventOpen(); }
    if (gPwrPending && !KeReadStateEvent(gPwrEv)) PowerCycleCheck(E, STATUS_SUCCESS, Tick);
    if (!E->Initialized) {
        if ((LONG)(Tick - E->NextInit) >= 0) {
            NTSTATUS st;
            E->NextInit = Tick + (E->InitTries < 20 ? 500 : 5000) / POLL_MS;
            E->InitTries++;
            st = ZInitChip(E);
            gInit = (ULONG)st;
            if (!NT_SUCCESS(st)) {
                if (gLostRun == 0 || gLostRun % 10 == 0)
                    TLOG(E, "init try %u failed %08x (ISR %04x, lines %u)", E->InitTries, (ULONG)st, gLastIsr & 0xFFFF, gLastIbmr & 3);
                gLostRun++;
                if (st == STATUS_IO_TIMEOUT || st == STATUS_IO_DEVICE_ERROR) {
                    I2cHardReset(E);
                    I2cBusRecover();
                    I2cReset(E);
                }
                gInfo = ((gLastIbmr & 3) << 28) | ((E->Clock ? (READ_REGISTER_ULONG(E->Clock) & 0xFF) : 0xEE) << 16) | (gLastIsr & 0xFFFF);
                PowerCycleCheck(E, st, Tick);
            } else {
                gNakRun = 0;
            }
            E->Initialized = (BOOLEAN)NT_SUCCESS(st);
            if (E->Initialized) {
                TLOG(E, "chip answering (init try %u, %u failed, %u ticks after it was lost)", E->InitTries, gLostRun, Tick - gLostTick);
                gLostRun = 0;
                E->LastAlive = E->LastProbe = Tick;
                E->InitTries = 0;
                E->HbSeen = FALSE;
                gWatchdog &= ~0x8000UL;
            }
        }
        return;
    }
    if (Tick - E->LastAlive > WD_TICKS && Tick - E->LastProbe > WD_TICKS) {
        USHORT ie = 0;
        BOOLEAN ok = (BOOLEAN)(NT_SUCCESS(ZReadU16(E, Z_INT_ENABLE, &ie)) && ie == Z_INT_MASK);
        E->LastProbe = Tick;
        if (ok && !(E->HbSeen && !E->AnyDown && Tick - E->LastAlive > WD_LOCK_TICKS)) {
            gWatchdog = (gWatchdog & 0xFF00FFFF) | ((gWatchdog + 0x10000) & 0x00FF0000);
        } else {
            TLOG(E, "watchdog: INT_ENABLE %04x (%s), heartbeat %s, last interrupt %u ticks ago - re-init",
                 ie, ok ? "kept" : "lost/failed", E->HbSeen ? "seen" : "never", Tick - E->LastAlive);
            gLostTick = Tick;
            gWatchdog = (gWatchdog & 0x00FFFFFF) | ((gWatchdog + 0x1000000) & 0xFF000000);
            ReleaseAllFingers(E);
            E->Initialized = FALSE;
            E->InitTries = 0;
            return;
        }
    }
    PollOnce(E);
}

static VOID PollThread(PVOID Context)
{
    GOYA_TOUCH *E = (GOYA_TOUCH *)Context;
    LARGE_INTEGER period;
    ULONG tick = 0;
    ULONGLONG start = KeQueryInterruptTime();

    E->NextInit = 0;
    period.QuadPart = -10000LL * POLL_MS;
    while (KeWaitForSingleObject(&E->StopEvent, Executive, KernelMode, FALSE, &period) == STATUS_TIMEOUT) {
        __try { PollStep(E, tick); }
        __except (GoyaTraceFilter(GetExceptionInformation(), 0x01)) { E->Initialized = FALSE; }
        tick = (ULONG)((KeQueryInterruptTime() - start) / (10000ULL * POLL_MS));
    }
    PsTerminateSystemThread(STATUS_SUCCESS);
}

/* ---- KMDF PnP / Power ------------------------------------------------------------------------- */

static VOID SetTwsi1Pins(VOID)
{
    PHYSICAL_ADDRESS pa;
    PULONG m;
    ULONG a, b;
    pa.QuadPart = MFPR_TWSI1_PHYS;
    m = (PULONG)MmMapIoSpace(pa, 8, MmNonCached);
    if (m == NULL) return;
    a = READ_REGISTER_ULONG(&m[0]);
    b = READ_REGISTER_ULONG(&m[1]);
    gInfo = (a << 16) | (b & 0xFFFF);
    if ((a & MFPR_TWSI1_MASK) != MFPR_TWSI1_VAL) { WRITE_REGISTER_ULONG(&m[0], (a & ~MFPR_TWSI1_MASK) | MFPR_TWSI1_VAL); }
    if ((b & MFPR_TWSI1_MASK) != MFPR_TWSI1_VAL) { WRITE_REGISTER_ULONG(&m[1], (b & ~MFPR_TWSI1_MASK) | MFPR_TWSI1_VAL); }
    MmUnmapIoSpace(m, 8);
}

static VOID SetIntPin(VOID)
{
    PHYSICAL_ADDRESS pa;
    PULONG m;
    if (gGpio == NULL) {
        pa.QuadPart = GPIO_PHYS;
        gGpio = (PUCHAR)MmMapIoSpace(pa, 0x200, MmNonCached);
    }
    pa.QuadPart = MFPR_GPIO94_PHYS;
    m = (PULONG)MmMapIoSpace(pa, 4, MmNonCached);
    if (m != NULL) {
        ULONG v = READ_REGISTER_ULONG(m);
        gIntInfo = v << 16;
        WRITE_REGISTER_ULONG(m, (v & ~(7UL | 0xE000UL)) | 0xC000UL);
        MmUnmapIoSpace(m, 4);
    }
    if (gGpio != NULL) WRITE_REGISTER_ULONG((PULONG)(gGpio + GPIO94_BANK + GPIO_GCDR), GPIO94_BIT);
}

static NTSTATUS OnPrepareHardware_(WDFDEVICE Device, WDFCMRESLIST Raw, WDFCMRESLIST Translated)
{
    GOYA_TOUCH *E = GetTouch(Device);
    PHYSICAL_ADDRESS pa;
    UNREFERENCED_PARAMETER(Raw);
    UNREFERENCED_PARAMETER(Translated);

    GT_GUARD(0x03, SetTwsi1Pins(), (VOID)0);
    GT_GUARD(0x04, SetIntPin(), (VOID)0);

    pa.QuadPart = TWSI1_PHYS;
    E->Twsi = (PUCHAR)MmMapIoSpace(pa, TWSI1_LEN, MmNonCached);
    pa.QuadPart = APBC_TWSI1_PHYS;
    E->Clock = (PULONG)MmMapIoSpace(pa, sizeof(ULONG), MmNonCached);
    gClk = E->Clock;
    if (E->Twsi == NULL) { gStage = 0x1F; return STATUS_INSUFFICIENT_RESOURCES; }
    return STATUS_SUCCESS;
}

static NTSTATUS OnPrepareHardware(WDFDEVICE Device, WDFCMRESLIST Raw, WDFCMRESLIST Translated)
{
    NTSTATUS r_ = STATUS_UNSUCCESSFUL;
    GT_GUARD(0x05, r_ = OnPrepareHardware_(Device, Raw, Translated), r_ = STATUS_UNSUCCESSFUL);
    return r_;
}

static NTSTATUS OnReleaseHardware_(WDFDEVICE Device, WDFCMRESLIST Translated)
{
    GOYA_TOUCH *E = GetTouch(Device);
    UNREFERENCED_PARAMETER(Translated);
    if (E->Twsi != NULL) { MmUnmapIoSpace(E->Twsi, TWSI1_LEN); E->Twsi = NULL; }
    gClk = NULL;
    if (E->Clock != NULL) { MmUnmapIoSpace(E->Clock, sizeof(ULONG)); E->Clock = NULL; }
    if (gGpio != NULL) { MmUnmapIoSpace(gGpio, 0x200); gGpio = NULL; }
    return STATUS_SUCCESS;
}

static NTSTATUS OnReleaseHardware(WDFDEVICE Device, WDFCMRESLIST Translated)
{
    NTSTATUS r_ = STATUS_SUCCESS;
    GT_GUARD(0x06, r_ = OnReleaseHardware_(Device, Translated), r_ = STATUS_SUCCESS);
    return r_;
}

static NTSTATUS OnD0Entry_(WDFDEVICE Device, WDF_POWER_DEVICE_STATE Prev)
{
    GOYA_TOUCH *E = GetTouch(Device);
    HANDLE h;
    NTSTATUS st;
    UNREFERENCED_PARAMETER(Prev);

    E->Initialized = FALSE;
    E->InitTries = 0;
    E->ReadFailRun = 0;
    RtlZeroMemory(E->WasDown, sizeof(E->WasDown));
    E->AnyDown = FALSE;
    KeInitializeEvent(&E->StopEvent, NotificationEvent, FALSE);

    st = PsCreateSystemThread(&h, THREAD_ALL_ACCESS, NULL, NULL, NULL, PollThread, E);
    if (!NT_SUCCESS(st)) { gStage = 0x1F; return st; }
    ObReferenceObjectByHandle(h, THREAD_ALL_ACCESS, NULL, KernelMode, (PVOID *)&E->Thread, NULL);
    ZwClose(h);
    gStage = 0x11;
    return STATUS_SUCCESS;
}

static NTSTATUS OnD0Entry(WDFDEVICE Device, WDF_POWER_DEVICE_STATE Prev)
{
    NTSTATUS r_ = STATUS_UNSUCCESSFUL;
    GT_GUARD(0x07, r_ = OnD0Entry_(Device, Prev), r_ = STATUS_UNSUCCESSFUL);
    return r_;
}

static NTSTATUS OnD0Exit_(WDFDEVICE Device, WDF_POWER_DEVICE_STATE Target)
{
    GOYA_TOUCH *E = GetTouch(Device);
    UNREFERENCED_PARAMETER(Target);
    if (E->Thread != NULL) {
        KeSetEvent(&E->StopEvent, IO_NO_INCREMENT, FALSE);
        KeWaitForSingleObject(E->Thread, Executive, KernelMode, FALSE, NULL);
        ObDereferenceObject(E->Thread);
        E->Thread = NULL;
    }
    ReleaseAllFingers(E);
    E->Initialized = FALSE;
    return STATUS_SUCCESS;
}

static NTSTATUS OnD0Exit(WDFDEVICE Device, WDF_POWER_DEVICE_STATE Target)
{
    NTSTATUS r_ = STATUS_SUCCESS;
    GT_GUARD(0x08, r_ = OnD0Exit_(Device, Target), r_ = STATUS_SUCCESS);
    return r_;
}

static NTSTATUS OnDeviceAdd_(WDFDRIVER Driver, PWDFDEVICE_INIT Init)
{
    NTSTATUS st;
    WDF_PNPPOWER_EVENT_CALLBACKS pnp;
    WDF_OBJECT_ATTRIBUTES a;
    WDFDEVICE dev;
    HIDMINI_CONFIG hc;
    GOYA_TOUCH *E;
    UNREFERENCED_PARAMETER(Driver);

    WdfFdoInitSetFilter(Init);

    WDF_PNPPOWER_EVENT_CALLBACKS_INIT(&pnp);
    pnp.EvtDevicePrepareHardware = OnPrepareHardware;
    pnp.EvtDeviceReleaseHardware = OnReleaseHardware;
    pnp.EvtDeviceD0Entry = OnD0Entry;
    pnp.EvtDeviceD0Exit = OnD0Exit;
    WdfDeviceInitSetPnpPowerEventCallbacks(Init, &pnp);

    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&a, GOYA_TOUCH);
    a.ExecutionLevel = WdfExecutionLevelPassive;
    st = WdfDeviceCreate(&Init, &a, &dev);
    if (!NT_SUCCESS(st)) { gStage = 0x0E; gInit = (ULONG)st; return st; }

    E = GetTouch(dev);
    E->Device = dev;

    RtlZeroMemory(&hc, sizeof(hc));
    hc.ReportDescriptor = gReportDesc;
    hc.ReportDescriptorLength = sizeof(gReportDesc);
    hc.VendorId = 0x14E5;           /* Zinitix */
    hc.ProductId = 0x0532;          /* BT532 */
    hc.VersionNumber = 0x0200;
    hc.GetFeature = TouchGetFeature;
    hc.Ctx = E;
    st = HidMiniCreate(dev, &hc);
    if (!NT_SUCCESS(st)) { gStage = 0x0F; gInit = (ULONG)st; return st; }

    gStage = 0x02;
    return STATUS_SUCCESS;
}

static NTSTATUS OnDeviceAdd(WDFDRIVER Driver, PWDFDEVICE_INIT Init)
{
    NTSTATUS r_ = STATUS_UNSUCCESSFUL;
    GT_GUARD(0x02, r_ = OnDeviceAdd_(Driver, Init), r_ = STATUS_UNSUCCESSFUL);
    return r_;
}

static VOID OnDriverUnload(WDFDRIVER Driver)
{
    UNREFERENCED_PARAMETER(Driver);
    if (gHbThread != NULL) {
        KeSetEvent(&gHbStop, IO_NO_INCREMENT, FALSE);
        KeWaitForSingleObject(gHbThread, Executive, KernelMode, FALSE, NULL);
        ObDereferenceObject(gHbThread);
        gHbThread = NULL;
    }
    if (gPwrEvH != NULL) { ZwClose(gPwrEvH); gPwrEvH = NULL; gPwrEv = NULL; }
}

static NTSTATUS DriverEntry_(PDRIVER_OBJECT DriverObject, PUNICODE_STRING RegistryPath)
{
    WDF_DRIVER_CONFIG cfg;
    NTSTATUS st;
    HANDLE h;

    WDF_DRIVER_CONFIG_INIT(&cfg, OnDeviceAdd);
    cfg.DriverPoolTag = GT_TAG;
    cfg.EvtDriverUnload = OnDriverUnload;
    st = WdfDriverCreate(DriverObject, RegistryPath, WDF_NO_OBJECT_ATTRIBUTES, &cfg, WDF_NO_HANDLE);
    if (!NT_SUCCESS(st)) return st;

    gStage = 0x00;
    KeInitializeEvent(&gHbStop, NotificationEvent, FALSE);
    if (NT_SUCCESS(PsCreateSystemThread(&h, THREAD_ALL_ACCESS, NULL, NULL, NULL, HeartbeatThread, NULL))) {
        ObReferenceObjectByHandle(h, THREAD_ALL_ACCESS, NULL, KernelMode, (PVOID *)&gHbThread, NULL);
        ZwClose(h);
    }
    return STATUS_SUCCESS;
}

NTSTATUS DriverEntry(PDRIVER_OBJECT DriverObject, PUNICODE_STRING RegistryPath)
{
    NTSTATUS r_ = STATUS_UNSUCCESSFUL;
    GT_GUARD(0x00, r_ = DriverEntry_(DriverObject, RegistryPath), r_ = STATUS_UNSUCCESSFUL);
    return r_;
}
