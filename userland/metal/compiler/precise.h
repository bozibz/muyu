// SPDX-License-Identifier: BSD-2-Clause-Patent
// Maths functions of 32-bit floats with the accuracy that Metal promises outside of fast math. The hardware's own fall short of it.
#pragma once
#include "compiler/nir/nir_builder.h"

namespace compiler {

struct Math {
    nir_builder *b;
    uint32_t before;
    Math(nir_builder *b, uint32_t added) : b(b), before(b->fp_math_ctrl) { b->fp_math_ctrl |= added; }
    ~Math() { b->fp_math_ctrl = before; }
};

struct Exact : Math {
    explicit Exact(nir_builder *b) : Math(b, nir_fp_exact) {}
};

namespace precise {

// What to multiply both sides of a quotient by, of which GREATER is the greater magnitude. A divisor above 2^126 has a reciprocal below
// 2^-126, which is zero to the hardware.
nir_def *quotientScale(nir_builder *, nir_def *greater);
nir_def *divide(nir_builder *, nir_def *x, nir_def *y);              // also of halves
nir_def *squareRoot(nir_builder *, nir_def *);
nir_def *remainder(nir_builder *, nir_def *x, nir_def *y);            // with the sign of x
nir_def *exponential(nir_builder *, nir_def *);
nir_def *powerOfTen(nir_builder *, nir_def *);
nir_def *powerOfMagnitude(nir_builder *, nir_def *x, nir_def *y);     // |x| to the y

struct Wave {
    nir_def *sine, *cosine;
};
Wave wave(nir_builder *, nir_def *radians);
Wave waveOfHalfTurns(nir_builder *, nir_def *);

}  // namespace precise
}  // namespace compiler
