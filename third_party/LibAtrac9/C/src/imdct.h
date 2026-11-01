#pragma once

#include "structures.h"

void RunImdctRef(Mdct* mdct, double* input, double* output);
void RunImdct(Mdct* mdct, double* input, double* output);
