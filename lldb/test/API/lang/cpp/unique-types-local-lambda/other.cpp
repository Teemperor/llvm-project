#include "common.h"

C g_c;

void touch_c(C *) {}

int use_other() { return g_c.m.x; }
