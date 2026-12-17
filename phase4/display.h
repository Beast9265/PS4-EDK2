#pragma once
#include "../Ps4Pkg/Include/Ps4EarlyCon.h"
/* Early display (display.c). Returns PS4_ECON_UP_* bits; 0 = nothing came up. */
unsigned int ps4_display_early(PS4_EARLY_CON *con, const char *title);
