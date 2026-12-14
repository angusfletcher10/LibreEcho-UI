#ifndef LIBREECHO_WAKE_ENGINE_MWW_QUANTIZE_H
#define LIBREECHO_WAKE_ENGINE_MWW_QUANTIZE_H

#include <cmath>
#include <cstdint>
#include <limits>

/*
 * Quantize one microWakeWord mel feature into the classifier's int8 input.
 * The float-to-int conversion is only defined inside the int8 range, so a
 * finite value beyond either end saturates instead of wrapping.  NaN has no
 * meaningful int8 value; it maps to the minimum so the conversion stays
 * defined.
 */
inline int8_t le_wake_engine_mww_quantize(double feature, double scale,
                                          int zero_point) {
  const double quantized = std::nearbyint(feature / scale + zero_point);

  if (!(quantized > static_cast<double>(std::numeric_limits<int8_t>::min())))
    return std::numeric_limits<int8_t>::min();
  if (quantized >= static_cast<double>(std::numeric_limits<int8_t>::max()))
    return std::numeric_limits<int8_t>::max();
  return static_cast<int8_t>(quantized);
}

#endif