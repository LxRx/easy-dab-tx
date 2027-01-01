// Stereo polyphase resampler with a finely adjustable ratio (for clock drift correction).
#pragma once
#include <Arduino.h>
#include <math.h>

class Resampler {
 public:
  static const int TAPS = 32, PHASES = 128;

  void begin(int inRate, int outRate) {
    base_ = (double)inRate / outRate;
    setPpm(0);
    pos_ = 0;
    memset(hist_, 0, sizeof(hist_));
    // Kaiser-windowed sinc, cut off just below the lower of the two Nyquist limits
    const double fc = 0.46 * min(1.0, (double)outRate / inRate), beta = 7.0;
    for (int p = 0; p <= PHASES; p++) {
      double h[TAPS], sum = 0;
      for (int k = 0; k < TAPS; k++) {
        double x = k - (TAPS / 2 - 1) - (double)p / PHASES;
        double r = x / (TAPS / 2);
        double w = fabs(r) >= 1 ? 0 : i0(beta * sqrt(1 - r * r)) / i0(beta);
        h[k] = w * (fabs(x) < 1e-9 ? 2 * fc : sin(2 * M_PI * fc * x) / (M_PI * x));
        sum += h[k];
      }
      for (int k = 0; k < TAPS; k++) coef_[p][k] = lround(h[k] / sum * 16384);   // Q14, unity gain
    }
  }

  // Positive ppm consumes input faster.
  void setPpm(float ppm) { step_ = (uint64_t)(base_ * (1.0 + ppm * 1e-6) * 4294967296.0); }

  // in: up to MAX_IN stereo frames. Returns the number of stereo frames written to out.
  static const int MAX_IN = 256;
  int process(const int16_t *in, int frames, int16_t *out) {
    memcpy(hist_ + (TAPS - 1) * 2, in, frames * 4);
    int n = 0;
    while ((int)(pos_ >> 32) < frames) {
      const uint32_t frac = (uint32_t)pos_;
      const int16_t *a = coef_[frac >> 25], *b = a + TAPS;
      const int32_t t = (frac >> 10) & 0x7FFF;
      const int16_t *x = hist_ + (int)(pos_ >> 32) * 2;
      int32_t l = 8192, r = 8192;
      for (int k = 0; k < TAPS; k++) {
        int32_t c = a[k] + (((b[k] - a[k]) * t) >> 15);
        l += c * x[2 * k];
        r += c * x[2 * k + 1];
      }
      out[2 * n]     = clip(l >> 14);
      out[2 * n + 1] = clip(r >> 14);
      n++;
      pos_ += step_;
    }
    pos_ -= (uint64_t)frames << 32;
    memmove(hist_, hist_ + frames * 2, (TAPS - 1) * 4);
    return n;
  }

 private:
  static double i0(double x) {
    double s = 1, t = 1;
    for (int k = 1; k < 30; k++) { t *= (x / (2 * k)) * (x / (2 * k)); s += t; }
    return s;
  }
  static int16_t clip(int32_t v) { return v > 32767 ? 32767 : v < -32768 ? -32768 : v; }

  double   base_ = 1;
  uint64_t step_ = 0, pos_ = 0;
  int16_t  coef_[PHASES + 1][TAPS];
  int16_t  hist_[(TAPS - 1 + MAX_IN) * 2];
};
