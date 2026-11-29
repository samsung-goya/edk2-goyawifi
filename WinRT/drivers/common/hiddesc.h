/* Readable HID Report Descriptor item macros for Goya HID drivers (goyatouch, goyakeys).
   Each macro expands to the standard USB HID short-item byte sequence. */
#pragma once

#define HID_U16(v)                  (UCHAR)((v) & 0xFF), (UCHAR)(((v) >> 8) & 0xFF)
#define HID_U32(v)                  (UCHAR)((v) & 0xFF), (UCHAR)(((v) >> 8) & 0xFF), \
                                    (UCHAR)(((v) >> 16) & 0xFF), (UCHAR)(((v) >> 24) & 0xFF)

/* Main items */
#define HID_COLLECTION(type)        0xA1, (type)
#define HID_COLLECTION_PHYSICAL     0x00
#define HID_COLLECTION_APPLICATION  0x01
#define HID_COLLECTION_LOGICAL      0x02
#define HID_END_COLLECTION()        0xC0

#define HID_INPUT(flags)            0x81, (flags)
#define HID_OUTPUT(flags)           0x91, (flags)
#define HID_FEATURE(flags)          0xB1, (flags)
#define HID_DATA_ARRAY              0x00    /* Data, Array, Abs */
#define HID_DATA_VAR_ABS            0x02    /* Data, Var, Abs */
#define HID_CONST_VAR_ABS           0x03    /* Const, Var, Abs */

/* Global items */
#define HID_USAGE_PAGE(page)        0x05, (page)
#define HID_PAGE_GENERIC_DESKTOP    0x01
#define HID_PAGE_KEYBOARD           0x07
#define HID_PAGE_CONSUMER           0x0C
#define HID_PAGE_DIGITIZERS         0x0D

#define HID_LOGICAL_MIN_1(v)        0x15, (v)
#define HID_LOGICAL_MAX_1(v)        0x25, (v)
#define HID_LOGICAL_MAX_2(v)        0x26, HID_U16(v)
#define HID_LOGICAL_MAX_4(v)        0x27, HID_U32(v)
#define HID_PHYSICAL_MIN_1(v)       0x35, (v)
#define HID_PHYSICAL_MAX_1(v)       0x45, (v)
#define HID_PHYSICAL_MAX_2(v)       0x46, HID_U16(v)
#define HID_PHYSICAL_MAX_4(v)       0x47, HID_U32(v)

#define HID_UNIT_EXP(v)             0x55, (v)
#define HID_UNIT_1(v)               0x65, (v)
#define HID_UNIT_2(v)               0x66, HID_U16(v)
#define HID_UNIT_NONE               0x00
#define HID_UNIT_CENTIMETER         0x11
#define HID_UNIT_SECONDS            0x1001

#define HID_REPORT_SIZE(bits)       0x75, (bits)
#define HID_REPORT_ID(id)           0x85, (id)
#define HID_REPORT_COUNT(cnt)       0x95, (cnt)

/* Local items */
#define HID_USAGE_1(u)              0x09, (u)
#define HID_USAGE_2(u)              0x0A, HID_U16(u)
#define HID_USAGE_MIN_1(u)          0x19, (u)
#define HID_USAGE_MAX_1(u)          0x29, (u)

/* Generic Desktop usages (0x01) */
#define HID_USAGE_KEYBOARD          0x06
#define HID_USAGE_X                 0x30
#define HID_USAGE_Y                 0x31

/* Digitizer usages (0x0D) */
#define HID_USAGE_TOUCH_SCREEN      0x04
#define HID_USAGE_FINGER            0x22
#define HID_USAGE_IN_RANGE          0x32
#define HID_USAGE_TIP_SWITCH        0x42
#define HID_USAGE_CONTACT_ID        0x51
#define HID_USAGE_CONTACT_COUNT     0x54
#define HID_USAGE_CONTACT_MAX       0x55
#define HID_USAGE_SCAN_TIME         0x56

/* Consumer usages (0x0C) */
#define HID_USAGE_CONSUMER_CONTROL  0x01
#define HID_USAGE_AC_BACK           0x0224
