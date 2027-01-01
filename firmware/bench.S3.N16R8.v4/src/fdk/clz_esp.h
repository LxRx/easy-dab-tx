/* ESP32 port: count-leading-zeros through the compiler builtin (NSAU on Xtensa). */
#ifndef CLZ_ESP_H
#define CLZ_ESP_H
#define FUNCTION_fixnormz_D
#define FUNCTION_fixnorm_D
inline INT fixnormz_D(LONG value) { return value ? __builtin_clz((unsigned)value) : 32; }
inline INT fixnorm_D(LONG value) {
  if (value == 0) return 0;
  if (value < 0) value = ~value;
  return fixnormz_D(value) - 1;
}
#endif
