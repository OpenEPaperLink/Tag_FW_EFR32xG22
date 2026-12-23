#ifndef OEPL_LED_H
#define OEPL_LED_H

// -----------------------------------------------------------------------------
//                                   Includes
// -----------------------------------------------------------------------------
#include <stdint.h>
#include <stdbool.h>

// -----------------------------------------------------------------------------
//                              Macros and Typedefs
// -----------------------------------------------------------------------------

// -----------------------------------------------------------------------------
//                                Global Variables
// -----------------------------------------------------------------------------

// -----------------------------------------------------------------------------
//                          Public Function Declarations
// -----------------------------------------------------------------------------

/**************************************************************************//**
 * Start an LED pattern, replacing any pattern that is playing. A pattern with
 * another mode than 1 (such as all zeroes) stops the LED.
 *
 * Input is the 12-byte LED control payload (struct ledFlash) as defined in
 * https://github.com/OpenEPaperLink/OpenEPaperLink/wiki/Led-control
 *
 * Returns true if a pattern started playing.
 *****************************************************************************/
bool oepl_led_flash_sequence(const uint8_t led_data[12]);

/**************************************************************************//**
 * Abort the LED flash sequence (if one is currently ongoing). If no sequence
 * is in progress, this call is a no-op.
 *****************************************************************************/
void oepl_led_abort(void);

/**************************************************************************//**
 * Whether an LED pattern is playing.
 *****************************************************************************/
bool oepl_led_is_active(void);

#endif