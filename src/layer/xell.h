#pragma once
#include "common.h"

// XeLL (Intel's low latency) through the Wine side. It only works while the XeFG service runs.
void xell_config(int on, int resend);       // sends the settings when they changed, or when told to
uint32_t xell_enter(void);                  // a game present begins: returns its frame number
void xell_submit(void);                     // a submit of the game's: the first one after the sleep ends its simulation
// XeLL's sleep for the frame after `frame`, unless that one has had it, with its markers if `hold`; returns the ms in it
double xell_next(uint32_t frame, int hold);
