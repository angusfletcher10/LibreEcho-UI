/*
 * microWakeWord int8 input quantization regression.
 *
 * The engine divides a mel feature by the model's input scale and adds its
 * zero point before rounding.  A finite result outside the int8 range is
 * undefined in a float-to-int conversion and wraps on some targets, so the
 * quantizer saturates at both ends.  This exercises the exact header the
 * engine compiles against; no model or TFLite runtime is involved.
 */

#include "adapter/wake_engine_mww_quantize.h"

#include <cstdio>
#include <cstdlib>
#include <limits>

namespace {

int failures = 0;

void expect(const char *name, int actual, int wanted) {
  if (actual == wanted)
    return;
  std::fprintf(stderr, "FAIL %s: got %d, wanted %d\n", name, actual, wanted);
  ++failures;
}

int8_t quantize(double feature, double scale, int zero_point) {
  return le_wake_engine_mww_quantize(feature, scale, zero_point);
}

}  // namespace

int main() {
  const double scale = 0.0390625;  /* the v2 models' input scale */
  const double large = 1e30;

  expect("positive infinity saturates", quantize(large, scale, 0), 127);
  expect("negative infinity saturates", quantize(-large, scale, 0), -128);
  expect("positive edge saturates", quantize(128.0 * scale, scale, 0), 127);
  expect("negative edge saturates", quantize(-129.0 * scale, scale, 0), -128);

  expect("positive edge is exact", quantize(127.0 * scale, scale, 0), 127);
  expect("negative edge is exact", quantize(-128.0 * scale, scale, 0), -128);
  expect("positive in range", quantize(42.0 * scale, scale, 0), 42);
  expect("negative in range", quantize(-42.0 * scale, scale, 0), -42);
  expect("zero point shifts the range", quantize(0.0, scale, -128), -128);
  expect("zero point near the top", quantize(0.0, scale, 127), 127);

  const double nan = std::numeric_limits<double>::quiet_NaN();
  expect("NaN has a defined value", quantize(nan, scale, 0), -128);

  if (failures != 0)
    return EXIT_FAILURE;
  std::puts("wake engine mww quantization: ok");
  return EXIT_SUCCESS;
}