/** @file
  Zinitix BT532 capacitive touch keys (Menu / Back) over TWSI1.

  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#ifndef TOUCH_KEYS_H_
#define TOUCH_KEYS_H_

#include <Uefi.h>

#define TOUCH_KEY_MENU  BIT0
#define TOUCH_KEY_BACK  BIT1

/**
  Ensure LDO1 (2.8 V), TWSI1 pins, and the Zinitix BT532 are initialized for
  capacitive key events. Fails gracefully if the chip does not answer.

  @retval EFI_SUCCESS  BT532 initialized and ready to poll.
  @retval Other        Chip absent or bus error; capacitive keys disabled.
**/
EFI_STATUS
TouchKeysInit (
  VOID
  );

/**
  Poll GPIO94 (TSP_INT) and return newly pressed capacitive keys
  (TOUCH_KEY_MENU / TOUCH_KEY_BACK). Does no I2C traffic when INT is high.
**/
UINT32
TouchKeysPoll (
  VOID
  );

/**
  Returns TRUE if the BT532 capacitive key interface initialized cleanly.
**/
BOOLEAN
TouchKeysIsReady (
  VOID
  );

#endif // TOUCH_KEYS_H_
