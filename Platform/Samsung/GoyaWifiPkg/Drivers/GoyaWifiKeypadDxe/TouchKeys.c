/** @file
  Zinitix BT532 capacitive touch keys (Menu / Back) over polled TWSI1.

  Based on the goyawifi Linux 4.19 zinitix driver and WinRT goyatouch:
  - LDO1 = 2.8 V (88PM822)
  - TWSI1 @ 0xD4010800 (GPIO87 SCL / GPIO88 SDA in AF5)
  - TSP_INT = GPIO94 (AF0, pull-up, active low)
  - Zinitix BT532 @ 0x20: ZINITIX_ICON_STATUS_REG (0x00AA) bits 1 (Menu) and 2 (Back)

  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#include <Uefi.h>
#include <Library/DebugLib.h>
#include <Library/IoLib.h>
#include <Library/Pm822Lib.h>
#include <Library/TimerLib.h>
#include <Pxa988.h>

#include "TouchKeys.h"

#define I2C_IBMR      0x00
#define I2C_IDBR      0x08
#define I2C_ICR       0x10
#define I2C_ISR       0x18

#define ICR_START     BIT0
#define ICR_STOP      BIT1
#define ICR_ACKNAK    BIT2
#define ICR_TB        BIT3
#define ICR_SCLE      BIT5
#define ICR_IUE       BIT6
#define ICR_FM        BIT15

#define ISR_ACKNAK    BIT1
#define ISR_ITE       BIT6
#define ISR_IRF       BIT7

#define ZINITIX_ADDR              0x20
#define ZINITIX_SWRESET_CMD       0x0000
#define ZINITIX_CLEAR_INT_CMD     0x0003
#define ZINITIX_TOUCH_MODE        0x0010
#define ZINITIX_FINGER_NUM        0x0015
#define ZINITIX_INIT_MODE         0x0019
#define ZINITIX_POINT_STATUS_REG  0x0080
#define ZINITIX_ICON_STATUS_REG   0x00AA
#define ZINITIX_BUTTON_NUM        0x00B0
#define ZINITIX_X_RESOLUTION      0x00C0
#define ZINITIX_Y_RESOLUTION      0x00C1
#define ZINITIX_INT_ENABLE_FLAG   0x00F0
#define ZINITIX_VENDOR_ENABLE     0xC000
#define ZINITIX_PROGRAM_START     0xC001
#define ZINITIX_NVM_INIT          0xC002
#define ZINITIX_INTN_CLEAR        0xC004
#define ZINITIX_CHIP_CODE         0xCC00

#define ZINITIX_BIT_ICON_EVENT    BIT15
#define ZINITIX_BIT_MUST_ZERO     BIT13
#define ZINITIX_ICON_MENU_BIT     BIT1
#define ZINITIX_ICON_BACK_BIT     BIT2

#define TWSI1_POLL_TIMEOUT_LOOPS  300   // 300 * 10 us = 3 ms

STATIC BOOLEAN  mTouchKeysReady = FALSE;

STATIC
VOID
Twsi1EnsureClock (
  VOID
  )
{
  if ((MmioRead32 (APBC_TWSI1) & (APBC_APBCLK | APBC_FNCLK | APBC_RST)) !=
      (APBC_APBCLK | APBC_FNCLK))
  {
    MmioWrite32 (APBC_TWSI1, APBC_APBCLK | APBC_FNCLK | APBC_RST);
    MicroSecondDelay (10);
    MmioWrite32 (APBC_TWSI1, APBC_APBCLK | APBC_FNCLK);
    MicroSecondDelay (10);
  }
}

STATIC
EFI_STATUS
Twsi1WaitIsr (
  IN UINT32  Bit
  )
{
  UINTN  Timeout;

  for (Timeout = 0; Timeout < TWSI1_POLL_TIMEOUT_LOOPS; Timeout++) {
    if ((MmioRead32 (PXA988_TWSI1_BASE + I2C_ISR) & Bit) != 0) {
      MmioWrite32 (PXA988_TWSI1_BASE + I2C_ISR, Bit);
      return EFI_SUCCESS;
    }

    MicroSecondDelay (10);
  }

  return EFI_TIMEOUT;
}

STATIC
EFI_STATUS
Twsi1Xfer (
  IN UINT8   Data,
  IN UINT32  Flags
  )
{
  EFI_STATUS  Status;

  MmioWrite32 (PXA988_TWSI1_BASE + I2C_IDBR, Data);
  MmioWrite32 (PXA988_TWSI1_BASE + I2C_ICR, ICR_IUE | ICR_SCLE | ICR_FM | ICR_TB | Flags);
  Status = Twsi1WaitIsr (ISR_ITE);
  if (!EFI_ERROR (Status) &&
      ((MmioRead32 (PXA988_TWSI1_BASE + I2C_ISR) & ISR_ACKNAK) != 0))
  {
    Status = EFI_DEVICE_ERROR;
  }

  return Status;
}

STATIC
VOID
Twsi1Stop (
  VOID
  )
{
  MmioWrite32 (PXA988_TWSI1_BASE + I2C_ICR, ICR_IUE | ICR_SCLE | ICR_FM | ICR_STOP);
}

STATIC
EFI_STATUS
ZinitixWriteCmd (
  IN UINT16  Cmd
  )
{
  EFI_STATUS  Status;

  Twsi1EnsureClock ();
  Status = Twsi1Xfer (ZINITIX_ADDR << 1, ICR_START);
  if (!EFI_ERROR (Status)) {
    Status = Twsi1Xfer ((UINT8)(Cmd & 0xFF), 0);
  }

  if (!EFI_ERROR (Status)) {
    Status = Twsi1Xfer ((UINT8)(Cmd >> 8), ICR_STOP);
  }

  if (EFI_ERROR (Status)) {
    Twsi1Stop ();
  }

  MicroSecondDelay (20);
  return Status;
}

STATIC
EFI_STATUS
ZinitixWriteU16 (
  IN UINT16  Reg,
  IN UINT16  Value
  )
{
  EFI_STATUS  Status;

  Twsi1EnsureClock ();
  Status = Twsi1Xfer (ZINITIX_ADDR << 1, ICR_START);
  if (!EFI_ERROR (Status)) {
    Status = Twsi1Xfer ((UINT8)(Reg & 0xFF), 0);
  }

  if (!EFI_ERROR (Status)) {
    Status = Twsi1Xfer ((UINT8)(Reg >> 8), 0);
  }

  if (!EFI_ERROR (Status)) {
    Status = Twsi1Xfer ((UINT8)(Value & 0xFF), 0);
  }

  if (!EFI_ERROR (Status)) {
    Status = Twsi1Xfer ((UINT8)(Value >> 8), ICR_STOP);
  }

  if (EFI_ERROR (Status)) {
    Twsi1Stop ();
  }

  MicroSecondDelay (20);
  return Status;
}

STATIC
EFI_STATUS
ZinitixReadU16 (
  IN  UINT16  Reg,
  OUT UINT16  *Value
  )
{
  EFI_STATUS  Status;
  UINT8       Lo;
  UINT8       Hi;

  Twsi1EnsureClock ();
  Status = Twsi1Xfer (ZINITIX_ADDR << 1, ICR_START);
  if (!EFI_ERROR (Status)) {
    Status = Twsi1Xfer ((UINT8)(Reg & 0xFF), 0);
  }

  if (!EFI_ERROR (Status)) {
    Status = Twsi1Xfer ((UINT8)(Reg >> 8), ICR_STOP);
  }

  if (EFI_ERROR (Status)) {
    Twsi1Stop ();
    return Status;
  }

  MicroSecondDelay (50);

  Status = Twsi1Xfer ((ZINITIX_ADDR << 1) | 1, ICR_START);
  if (!EFI_ERROR (Status)) {
    MmioWrite32 (PXA988_TWSI1_BASE + I2C_ICR, ICR_IUE | ICR_SCLE | ICR_FM | ICR_TB);
    Status = Twsi1WaitIsr (ISR_IRF);
    Lo     = (UINT8)MmioRead32 (PXA988_TWSI1_BASE + I2C_IDBR);
  }

  if (!EFI_ERROR (Status)) {
    MmioWrite32 (
      PXA988_TWSI1_BASE + I2C_ICR,
      ICR_IUE | ICR_SCLE | ICR_FM | ICR_TB | ICR_STOP | ICR_ACKNAK
      );
    Status = Twsi1WaitIsr (ISR_IRF);
    Hi     = (UINT8)MmioRead32 (PXA988_TWSI1_BASE + I2C_IDBR);
  }

  if (EFI_ERROR (Status)) {
    Twsi1Stop ();
    return Status;
  }

  *Value = (UINT16)(Lo | ((UINT16)Hi << 8));
  MicroSecondDelay (20);
  return EFI_SUCCESS;
}

STATIC
BOOLEAN
TouchIntIsLow (
  VOID
  )
{
  return (MmioRead32 (GPIO_BANK (GOYAWIFI_TOUCH_INT_GPIO) + GPIO_GPLR) &
          (1U << (GOYAWIFI_TOUCH_INT_GPIO % 32))) == 0;
}

STATIC
VOID
EnsureTouchSupply (
  VOID
  )
{
  UINT8  Ena;
  UINT8  Vout;

  if (EFI_ERROR (Pm822Read (PM822_POWER_I2C_ADDR, PM800_LDO_ENA1_1, &Ena))) {
    return;
  }

  if ((Ena & PM800_LDO1_EN) == 0) {
    if (!EFI_ERROR (Pm822Read (PM822_POWER_I2C_ADDR, PM800_LDO1_VOUT, &Vout))) {
      Pm822Write (PM822_POWER_I2C_ADDR, PM800_LDO1_VOUT, (UINT8)((Vout & 0xF0) | PM822_LDO1_2V8));
      Pm822Write (PM822_POWER_I2C_ADDR, PM800_LDO_ENA1_1, (UINT8)(Ena | PM800_LDO1_EN));
      MicroSecondDelay (30000);
    }
  }
}

EFI_STATUS
TouchKeysInit (
  VOID
  )
{
  EFI_STATUS  Status;
  UINT16      ChipCode;
  UINTN       Index;

  mTouchKeysReady = FALSE;

  EnsureTouchSupply ();

  // Route GPIO87/GPIO88 to TWSI1 (AF5, LPM float) and GPIO94 to AF0 pull-up input
  MmioAndThenOr32 (
    PXA988_MFPR_BASE + MFPR_GPIO87,
    ~(UINT32)(MFPR_AF_MASK | MFPR_LPM_MASK),
    5 | MFPR_LPM_FLOAT
    );
  MmioAndThenOr32 (
    PXA988_MFPR_BASE + MFPR_GPIO88,
    ~(UINT32)(MFPR_AF_MASK | MFPR_LPM_MASK),
    5 | MFPR_LPM_FLOAT
    );
  MmioAndThenOr32 (
    PXA988_MFPR_BASE + MFPR_GPIO94,
    ~(UINT32)(MFPR_AF_MASK | MFPR_PULL_MASK),
    MFPR_PULL_UP
    );
  MmioWrite32 (
    GPIO_BANK (GOYAWIFI_TOUCH_INT_GPIO) + GPIO_GCDR,
    1U << (GOYAWIFI_TOUCH_INT_GPIO % 32)
    );

  Twsi1EnsureClock ();

  // Power-on / vendor unlock sequence (zinitix_send_power_on_sequence)
  Status = ZinitixWriteU16 (ZINITIX_VENDOR_ENABLE, 0x0001);
  if (EFI_ERROR (Status)) {
    DEBUG ((DEBUG_WARN, "TouchKeys: BT532 not responding (%r), capacitive keys disabled\n", Status));
    return Status;
  }

  Status = ZinitixReadU16 (ZINITIX_CHIP_CODE, &ChipCode);
  if (EFI_ERROR (Status)) {
    DEBUG ((DEBUG_WARN, "TouchKeys: chip code read failed (%r)\n", Status));
    return Status;
  }

  Status = ZinitixWriteCmd (ZINITIX_INTN_CLEAR);
  if (EFI_ERROR (Status)) {
    return Status;
  }

  Status = ZinitixWriteU16 (ZINITIX_NVM_INIT, 0x0001);
  if (EFI_ERROR (Status)) {
    return Status;
  }

  MicroSecondDelay (2000);

  Status = ZinitixWriteU16 (ZINITIX_PROGRAM_START, 0x0001);
  if (EFI_ERROR (Status)) {
    return Status;
  }

  MicroSecondDelay (20000);

  Status = ZinitixWriteCmd (ZINITIX_SWRESET_CMD);
  if (EFI_ERROR (Status)) {
    return Status;
  }

  MicroSecondDelay (15000);

  ZinitixWriteU16 (ZINITIX_X_RESOLUTION, 600);
  ZinitixWriteU16 (ZINITIX_Y_RESOLUTION, 1024);
  ZinitixWriteU16 (ZINITIX_BUTTON_NUM, 4);
  ZinitixWriteU16 (ZINITIX_FINGER_NUM, 5);
  ZinitixWriteU16 (ZINITIX_INIT_MODE, 0);
  ZinitixWriteU16 (ZINITIX_TOUCH_MODE, 0);
  Status = ZinitixWriteU16 (ZINITIX_INT_ENABLE_FLAG, ZINITIX_BIT_ICON_EVENT);
  if (EFI_ERROR (Status)) {
    return Status;
  }

  for (Index = 0; Index < 10; Index++) {
    ZinitixWriteCmd (ZINITIX_CLEAR_INT_CMD);
  }

  mTouchKeysReady = TRUE;
  DEBUG ((DEBUG_INFO, "TouchKeys: BT532 ready (chip code 0x%04x)\n", ChipCode));
  return EFI_SUCCESS;
}

UINT32
TouchKeysPoll (
  VOID
  )
{
  UINT16  PtStatus;
  UINT16  IconEvents;
  UINT32  Pressed;

  if (!mTouchKeysReady || !TouchIntIsLow ()) {
    return 0;
  }

  Pressed = 0;
  if (!EFI_ERROR (ZinitixReadU16 (ZINITIX_POINT_STATUS_REG, &PtStatus)) &&
      (PtStatus != 0) &&
      (PtStatus != 0xFFFF) &&
      ((PtStatus & ZINITIX_BIT_MUST_ZERO) == 0) &&
      ((PtStatus & ZINITIX_BIT_ICON_EVENT) != 0))
  {
    if (!EFI_ERROR (ZinitixReadU16 (ZINITIX_ICON_STATUS_REG, &IconEvents))) {
      if ((IconEvents & ZINITIX_ICON_MENU_BIT) != 0) {
        Pressed |= TOUCH_KEY_MENU;
      }

      if ((IconEvents & ZINITIX_ICON_BACK_BIT) != 0) {
        Pressed |= TOUCH_KEY_BACK;
      }
    }
  }

  ZinitixWriteCmd (ZINITIX_CLEAR_INT_CMD);
  return Pressed;
}

BOOLEAN
TouchKeysIsReady (
  VOID
  )
{
  return mTouchKeysReady;
}
