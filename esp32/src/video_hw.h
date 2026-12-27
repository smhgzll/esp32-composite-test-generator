// I2S0 + DMA + audio PLL -> built-in DAC. Composite video comes out of GPIO25.
#pragma once
#include "cvbs_core.h"

bool videoBegin(const CvbsConfig &cfg);     // call once, on the core that renders
void videoStop();
void videoRestart(const CvbsConfig &cfg);   // change standard / settings
int videoLoadPercent();                     // CPU time spent rendering
uint32_t videoLateLines();                  // lines rendered later than planned
