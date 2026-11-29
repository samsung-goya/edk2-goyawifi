/** @file
  goyawifi hardware and capacitive keys as EFI Simple Text Input / Ex devices.

  Physical keys:
    - Volume Up   : GPIO 1  (active low, internal pull-up)  -> SCAN_UP
    - Volume Down : GPIO 2  (active low, internal pull-up)  -> SCAN_DOWN
    - Home        : GPIO 13 (active low, external pull-up)  -> CHAR_CARRIAGE_RETURN
    - Power       : 88PM822 ONKEY STATUS_1 bit 0 (TWSI2)    -> SCAN_ESC

  Capacitive keys (Zinitix BT532 on TWSI1):
    - Menu        : BT532 icon bit 1                        -> SCAN_F2
    - Back        : BT532 icon bit 2                        -> SCAN_ESC

  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#include <Uefi.h>
#include <Guid/ConsoleInDevice.h>
#include <Guid/EventGroup.h>
#include <Library/BaseLib.h>
#include <Library/BaseMemoryLib.h>
#include <Library/DebugLib.h>
#include <Library/IoLib.h>
#include <Library/Pm822Lib.h>
#include <Library/TimerLib.h>
#include <Library/UefiBootServicesTableLib.h>
#include <Protocol/DevicePath.h>
#include <Protocol/SimpleTextIn.h>
#include <Protocol/SimpleTextInEx.h>
#include <Pxa988.h>

#include "TouchKeys.h"

#define KEY_GPIO_POWER       0xFFFFFFFF   // not a GPIO: 88PM822 ONKEY status
#define KEY_POLL_PERIOD_US   10000        // 10 ms periodic poll
#define KEY_DEBOUNCE_TICKS   3            // 3 * 10 ms = 30 ms (matches DT debounce-interval)
#define KEY_QUEUE_SIZE       16
#define MAX_KEY_NOTIFIES     16

typedef struct {
  UINT32    Gpio;
  UINT16    ScanCode;
  CHAR16    Unicode;
} KEY_MAP;

STATIC CONST KEY_MAP  mKeys[] = {
  { 1,              SCAN_UP,   CHAR_NULL            },   // Volume Up
  { 2,              SCAN_DOWN, CHAR_NULL            },   // Volume Down
  { 13,             SCAN_NULL, CHAR_CARRIAGE_RETURN },   // Home
  { KEY_GPIO_POWER, SCAN_ESC,  CHAR_NULL            },   // Power = Esc
};

#pragma pack(1)
typedef struct {
  VENDOR_DEVICE_PATH          Vendor;
  EFI_DEVICE_PATH_PROTOCOL    End;
} KEYPAD_DEVICE_PATH;
#pragma pack()

STATIC KEYPAD_DEVICE_PATH  mDevicePath = {
  {
    {
      HARDWARE_DEVICE_PATH, HW_VENDOR_DP,
      { (UINT8)sizeof (VENDOR_DEVICE_PATH), (UINT8)(sizeof (VENDOR_DEVICE_PATH) >> 8) }
    },
    { 0x2f1e7c40, 0x6b8d, 0x4a3e, { 0xb5, 0x91, 0x7c, 0x0d, 0x3e, 0x2a, 0x1f, 0x58 } }
  },
  {
    END_DEVICE_PATH_TYPE, END_ENTIRE_DEVICE_PATH_SUBTYPE,
    { sizeof (EFI_DEVICE_PATH_PROTOCOL), 0 }
  }
};

typedef struct {
  BOOLEAN                    Used;
  EFI_KEY_DATA               KeyData;
  EFI_KEY_NOTIFY_FUNCTION    Callback;
} KEY_NOTIFY_ENTRY;

STATIC EFI_SIMPLE_TEXT_INPUT_PROTOCOL     mTextIn;
STATIC EFI_SIMPLE_TEXT_INPUT_EX_PROTOCOL  mTextInEx;
STATIC EFI_HANDLE                         mHandle;
STATIC EFI_EVENT                          mPollTimer;

STATIC BOOLEAN           mStableState[ARRAY_SIZE (mKeys)];
STATIC BOOLEAN           mLastRaw[ARRAY_SIZE (mKeys)];
STATIC UINT8             mStableTicks[ARRAY_SIZE (mKeys)];
STATIC UINTN             mTickCount;

STATIC EFI_KEY_DATA      mQueue[KEY_QUEUE_SIZE];
STATIC UINTN             mQueueHead;
STATIC UINTN             mQueueTail;

STATIC KEY_NOTIFY_ENTRY  mNotifies[MAX_KEY_NOTIFIES];

STATIC
BOOLEAN
QueueIsEmpty (
  VOID
  )
{
  return mQueueHead == mQueueTail;
}

STATIC
VOID
QueuePush (
  IN UINT16  ScanCode,
  IN CHAR16  UnicodeChar
  )
{
  EFI_TPL       OldTpl;
  UINTN         NextTail;
  EFI_KEY_DATA  KeyData;
  UINTN         Index;

  ZeroMem (&KeyData, sizeof (KeyData));
  KeyData.Key.ScanCode            = ScanCode;
  KeyData.Key.UnicodeChar         = UnicodeChar;
  KeyData.KeyState.KeyShiftState  = EFI_SHIFT_STATE_VALID;
  KeyData.KeyState.KeyToggleState = EFI_TOGGLE_STATE_VALID;

  OldTpl   = gBS->RaiseTPL (TPL_NOTIFY);
  NextTail = (mQueueTail + 1) % KEY_QUEUE_SIZE;
  if (NextTail != mQueueHead) {
    mQueue[mQueueTail] = KeyData;
    mQueueTail         = NextTail;
  }
  gBS->RestoreTPL (OldTpl);

  // Fire registered key-notify callbacks at TPL_CALLBACK
  for (Index = 0; Index < MAX_KEY_NOTIFIES; Index++) {
    if (!mNotifies[Index].Used) {
      continue;
    }

    if ((mNotifies[Index].KeyData.Key.ScanCode == ScanCode) &&
        (mNotifies[Index].KeyData.Key.UnicodeChar == UnicodeChar))
    {
      mNotifies[Index].Callback (&KeyData);
    }
  }
}

STATIC
BOOLEAN
QueuePop (
  OUT EFI_KEY_DATA  *KeyData
  )
{
  EFI_TPL  OldTpl;
  BOOLEAN  Ok;

  OldTpl = gBS->RaiseTPL (TPL_NOTIFY);
  if (mQueueHead == mQueueTail) {
    Ok = FALSE;
  } else {
    *KeyData   = mQueue[mQueueHead];
    mQueueHead = (mQueueHead + 1) % KEY_QUEUE_SIZE;
    Ok         = TRUE;
  }

  gBS->RestoreTPL (OldTpl);
  return Ok;
}

STATIC
BOOLEAN
KeyIsDown (
  IN UINT32  Gpio
  )
{
  UINT8  Status;

  if (Gpio == KEY_GPIO_POWER) {
    return !EFI_ERROR (Pm822Read (PM822_I2C_ADDR, PM800_STATUS_1, &Status)) &&
           ((Status & PM800_ONKEY_STS) != 0);
  }

  return (MmioRead32 (GPIO_BANK (Gpio) + GPIO_GPLR) & (1U << (Gpio % 32))) == 0;
}

STATIC
VOID
KeypadSample (
  VOID
  )
{
  UINTN    Index;
  BOOLEAN  Raw;
  UINT32   TouchPressed;

  mTickCount++;

  for (Index = 0; Index < ARRAY_SIZE (mKeys); Index++) {
    // Poll PMIC ONKEY over I2C every 20 ms; GPIOs every 10 ms
    if ((mKeys[Index].Gpio == KEY_GPIO_POWER) && ((mTickCount & 1) != 0)) {
      continue;
    }

    Raw = KeyIsDown (mKeys[Index].Gpio);
    if (Raw != mLastRaw[Index]) {
      mLastRaw[Index]     = Raw;
      mStableTicks[Index] = 1;
    } else if (mStableTicks[Index] < KEY_DEBOUNCE_TICKS) {
      mStableTicks[Index]++;
    }

    if ((mStableTicks[Index] >= KEY_DEBOUNCE_TICKS) && (Raw != mStableState[Index])) {
      mStableState[Index] = Raw;
      if (Raw) {
        QueuePush (mKeys[Index].ScanCode, mKeys[Index].Unicode);
      }
    }
  }

  TouchPressed = TouchKeysPoll ();
  if ((TouchPressed & TOUCH_KEY_MENU) != 0) {
    QueuePush (SCAN_F2, CHAR_NULL);
  }

  if ((TouchPressed & TOUCH_KEY_BACK) != 0) {
    QueuePush (SCAN_ESC, CHAR_NULL);
  }
}

STATIC
VOID
EFIAPI
KeypadTimerTick (
  IN EFI_EVENT  Event,
  IN VOID       *Context
  )
{
  KeypadSample ();
}

STATIC
EFI_STATUS
KeypadResetCommon (
  VOID
  )
{
  EFI_TPL  OldTpl;
  UINTN    Index;

  OldTpl     = gBS->RaiseTPL (TPL_NOTIFY);
  mQueueHead = 0;
  mQueueTail = 0;
  gBS->RestoreTPL (OldTpl);

  // Ignore keys already held, e.g. the one used to enter UEFI
  for (Index = 0; Index < ARRAY_SIZE (mKeys); Index++) {
    BOOLEAN  Down = KeyIsDown (mKeys[Index].Gpio);
    mStableState[Index] = Down;
    mLastRaw[Index]     = Down;
    mStableTicks[Index] = KEY_DEBOUNCE_TICKS;
  }

  // Drain any stale capacitive interrupt
  (VOID)TouchKeysPoll ();
  return EFI_SUCCESS;
}

STATIC
EFI_STATUS
EFIAPI
KeypadReset (
  IN EFI_SIMPLE_TEXT_INPUT_PROTOCOL  *This,
  IN BOOLEAN                         ExtendedVerification
  )
{
  return KeypadResetCommon ();
}

STATIC
EFI_STATUS
EFIAPI
KeypadReadKeyStroke (
  IN  EFI_SIMPLE_TEXT_INPUT_PROTOCOL  *This,
  OUT EFI_INPUT_KEY                   *Key
  )
{
  EFI_KEY_DATA  KeyData;

  if (Key == NULL) {
    return EFI_INVALID_PARAMETER;
  }

  if (!QueuePop (&KeyData)) {
    return EFI_NOT_READY;
  }

  *Key = KeyData.Key;
  return EFI_SUCCESS;
}

STATIC
EFI_STATUS
EFIAPI
KeypadResetEx (
  IN EFI_SIMPLE_TEXT_INPUT_EX_PROTOCOL  *This,
  IN BOOLEAN                            ExtendedVerification
  )
{
  return KeypadResetCommon ();
}

STATIC
EFI_STATUS
EFIAPI
KeypadReadKeyStrokeEx (
  IN  EFI_SIMPLE_TEXT_INPUT_EX_PROTOCOL  *This,
  OUT EFI_KEY_DATA                       *KeyData
  )
{
  if (KeyData == NULL) {
    return EFI_INVALID_PARAMETER;
  }

  if (!QueuePop (KeyData)) {
    return EFI_NOT_READY;
  }

  return EFI_SUCCESS;
}

STATIC
EFI_STATUS
EFIAPI
KeypadSetState (
  IN EFI_SIMPLE_TEXT_INPUT_EX_PROTOCOL  *This,
  IN EFI_KEY_TOGGLE_STATE               *KeyToggleState
  )
{
  if (KeyToggleState == NULL) {
    return EFI_INVALID_PARAMETER;
  }

  return EFI_SUCCESS;
}

STATIC
EFI_STATUS
EFIAPI
KeypadRegisterKeyNotify (
  IN  EFI_SIMPLE_TEXT_INPUT_EX_PROTOCOL  *This,
  IN  EFI_KEY_DATA                       *KeyData,
  IN  EFI_KEY_NOTIFY_FUNCTION            KeyNotificationFunction,
  OUT VOID                               **NotifyHandle
  )
{
  UINTN  Index;

  if ((KeyData == NULL) || (KeyNotificationFunction == NULL) || (NotifyHandle == NULL)) {
    return EFI_INVALID_PARAMETER;
  }

  for (Index = 0; Index < MAX_KEY_NOTIFIES; Index++) {
    if (!mNotifies[Index].Used) {
      mNotifies[Index].Used     = TRUE;
      mNotifies[Index].KeyData  = *KeyData;
      mNotifies[Index].Callback = KeyNotificationFunction;
      *NotifyHandle             = &mNotifies[Index];
      return EFI_SUCCESS;
    }
  }

  return EFI_OUT_OF_RESOURCES;
}

STATIC
EFI_STATUS
EFIAPI
KeypadUnregisterKeyNotify (
  IN EFI_SIMPLE_TEXT_INPUT_EX_PROTOCOL  *This,
  IN VOID                               *NotificationHandle
  )
{
  UINTN  Index;

  if (NotificationHandle == NULL) {
    return EFI_INVALID_PARAMETER;
  }

  for (Index = 0; Index < MAX_KEY_NOTIFIES; Index++) {
    if (mNotifies[Index].Used && (NotificationHandle == &mNotifies[Index])) {
      mNotifies[Index].Used = FALSE;
      return EFI_SUCCESS;
    }
  }

  return EFI_INVALID_PARAMETER;
}

STATIC
VOID
EFIAPI
KeypadWaitForKey (
  IN EFI_EVENT  Event,
  IN VOID       *Context
  )
{
  if (!QueueIsEmpty ()) {
    gBS->SignalEvent (Event);
  }
}

STATIC
VOID
EFIAPI
KeypadEndOfDxe (
  IN EFI_EVENT  Event,
  IN VOID       *Context
  )
{
  // Let ConPlatform/ConSplitter pick us up (we carry the ConsoleInDevice tag)
  gBS->ConnectController (mHandle, NULL, NULL, TRUE);
  gBS->CloseEvent (Event);
}

STATIC
VOID
EFIAPI
KeypadExitBootServices (
  IN EFI_EVENT  Event,
  IN VOID       *Context
  )
{
  if (mPollTimer != NULL) {
    gBS->SetTimer (mPollTimer, TimerCancel, 0);
    gBS->CloseEvent (mPollTimer);
    mPollTimer = NULL;
  }
}

STATIC
VOID
KeypadInitHardware (
  VOID
  )
{
  UINTN  Index;

  // Ensure GPIO APB and functional clocks are enabled before any GPIO register access
  MmioAndThenOr32 (APBC_GPIO, ~(UINT32)APBC_RST, APBC_APBCLK | APBC_FNCLK);
  MicroSecondDelay (10);

  DEBUG ((
    DEBUG_INFO,
    "Keypad before: APBC_GPIO=%08x APBC_KPC=%08x MFPR1=%08x MFPR2=%08x MFPR13=%08x GPLR0=%08x GPDR0=%08x\n",
    MmioRead32 (APBC_GPIO),
    MmioRead32 (APBC_KPC),
    MmioRead32 (PXA988_MFPR_BASE + MFPR_GPIO1),
    MmioRead32 (PXA988_MFPR_BASE + MFPR_GPIO2),
    MmioRead32 (PXA988_MFPR_BASE + MFPR_GPIO13),
    MmioRead32 (GPIO_BANK (0) + GPIO_GPLR),
    MmioRead32 (GPIO_BANK (0) + GPIO_GPDR)
    ));

  //
  // S-Boot leaves the volume keys in PXA keypad-controller mode. Stop the
  // keypad controller, gate its clock, and clear any pending KPC wake event.
  //
  if ((MmioRead32 (APBC_KPC) & APBC_APBCLK) != 0) {
    MmioWrite32 (PXA988_KPC_PC, 0);
    (VOID)MmioRead32 (PXA988_KPC_PC);
  }

  MmioWrite32 (APBC_KPC, 0);
  MmioOr32 (APMU_WAKE_CLR, APMU_WAKE_CLR_KPC);

  //
  // Configure pads to AF0 (GPIO) matching the 4.19 DT:
  // Vol+ (GPIO1) and Vol- (GPIO2) need internal pull-up + LPM drive high;
  // Home (GPIO13) has an external pull-up.
  //
  MmioAndThenOr32 (
    PXA988_MFPR_BASE + MFPR_GPIO1,
    ~(UINT32)(MFPR_AF_MASK | MFPR_PULL_MASK | MFPR_LPM_MASK | MFPR_EDGE_MASK),
    MFPR_PULL_UP | MFPR_LPM_DRIVE_HIGH
    );
  MmioAndThenOr32 (
    PXA988_MFPR_BASE + MFPR_GPIO2,
    ~(UINT32)(MFPR_AF_MASK | MFPR_PULL_MASK | MFPR_LPM_MASK | MFPR_EDGE_MASK),
    MFPR_PULL_UP | MFPR_LPM_DRIVE_HIGH
    );
  MmioAnd32 (
    PXA988_MFPR_BASE + MFPR_GPIO13,
    ~(UINT32)(MFPR_AF_MASK | MFPR_PULL_MASK | MFPR_EDGE_MASK)
    );

  // Flush posted MFPR writes and configure keys as GPIO inputs
  (VOID)MmioRead32 (PXA988_MFPR_BASE + MFPR_GPIO1);
  (VOID)MmioRead32 (PXA988_MFPR_BASE + MFPR_GPIO2);
  (VOID)MmioRead32 (PXA988_MFPR_BASE + MFPR_GPIO13);

  for (Index = 0; Index < ARRAY_SIZE (mKeys); Index++) {
    if (mKeys[Index].Gpio != KEY_GPIO_POWER) {
      MmioWrite32 (GPIO_BANK (mKeys[Index].Gpio) + GPIO_GCDR, 1U << (mKeys[Index].Gpio % 32));
    }
  }

  // Let internal pull-ups charge the pad capacitance before initial sampling
  MicroSecondDelay (50);

  DEBUG ((
    DEBUG_INFO,
    "Keypad after : MFPR1=%08x MFPR2=%08x MFPR13=%08x GPLR0=%08x GPDR0=%08x\n",
    MmioRead32 (PXA988_MFPR_BASE + MFPR_GPIO1),
    MmioRead32 (PXA988_MFPR_BASE + MFPR_GPIO2),
    MmioRead32 (PXA988_MFPR_BASE + MFPR_GPIO13),
    MmioRead32 (GPIO_BANK (0) + GPIO_GPLR),
    MmioRead32 (GPIO_BANK (0) + GPIO_GPDR)
    ));
}

EFI_STATUS
EFIAPI
KeypadInitialize (
  IN EFI_HANDLE        ImageHandle,
  IN EFI_SYSTEM_TABLE  *SystemTable
  )
{
  EFI_STATUS  Status;
  EFI_EVENT   EndOfDxe;
  EFI_EVENT   ExitBootServices;

  KeypadInitHardware ();
  (VOID)TouchKeysInit ();

  mTextIn.Reset         = KeypadReset;
  mTextIn.ReadKeyStroke = KeypadReadKeyStroke;

  mTextInEx.Reset               = KeypadResetEx;
  mTextInEx.ReadKeyStrokeEx     = KeypadReadKeyStrokeEx;
  mTextInEx.SetState            = KeypadSetState;
  mTextInEx.RegisterKeyNotify   = KeypadRegisterKeyNotify;
  mTextInEx.UnregisterKeyNotify = KeypadUnregisterKeyNotify;

  Status = gBS->CreateEvent (
                  EVT_NOTIFY_WAIT,
                  TPL_NOTIFY,
                  KeypadWaitForKey,
                  NULL,
                  &mTextIn.WaitForKey
                  );
  if (EFI_ERROR (Status)) {
    return Status;
  }

  Status = gBS->CreateEvent (
                  EVT_NOTIFY_WAIT,
                  TPL_NOTIFY,
                  KeypadWaitForKey,
                  NULL,
                  &mTextInEx.WaitForKeyEx
                  );
  if (EFI_ERROR (Status)) {
    return Status;
  }

  KeypadResetCommon ();

  Status = gBS->InstallMultipleProtocolInterfaces (
                  &mHandle,
                  &gEfiDevicePathProtocolGuid,
                  &mDevicePath,
                  &gEfiSimpleTextInProtocolGuid,
                  &mTextIn,
                  &gEfiSimpleTextInputExProtocolGuid,
                  &mTextInEx,
                  &gEfiConsoleInDeviceGuid,
                  NULL,
                  NULL
                  );
  if (EFI_ERROR (Status)) {
    return Status;
  }

  Status = gBS->CreateEvent (
                  EVT_TIMER | EVT_NOTIFY_SIGNAL,
                  TPL_CALLBACK,
                  KeypadTimerTick,
                  NULL,
                  &mPollTimer
                  );
  if (EFI_ERROR (Status)) {
    return Status;
  }

  Status = gBS->SetTimer (mPollTimer, TimerPeriodic, (UINT64)KEY_POLL_PERIOD_US * 10ULL);
  if (EFI_ERROR (Status)) {
    return Status;
  }

  Status = gBS->CreateEventEx (
                  EVT_NOTIFY_SIGNAL,
                  TPL_CALLBACK,
                  KeypadExitBootServices,
                  NULL,
                  &gEfiEventExitBootServicesGuid,
                  &ExitBootServices
                  );
  if (EFI_ERROR (Status)) {
    return Status;
  }

  return gBS->CreateEventEx (
                EVT_NOTIFY_SIGNAL,
                TPL_CALLBACK,
                KeypadEndOfDxe,
                NULL,
                &gEfiEndOfDxeEventGroupGuid,
                &EndOfDxe
                );
}
