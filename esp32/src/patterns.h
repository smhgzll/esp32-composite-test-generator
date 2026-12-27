// Built-in test patterns.
#pragma once
#include <stdint.h>

struct PatternInfo {
  const char *id, *name;
};
extern const PatternInfo kPatterns[];
extern const int kPatternCount;

// Draws a pattern by id, or a solid colour given as RRGGBB. False: unknown.
bool patternShow(const char *id);
// Clears the framebuffer to black and shows it.
void patternClear();
// Advances animated patterns; call once per field. False if nothing moves.
bool patternTick();
