/* ESP32 port: build the codec with -O2 (Arduino's default is -Os). Must be the first include.

   build_opt.h would be the usual way, but its copy step fails when the sketch path
   contains '+'. With the optimize pragma, this GCC does not inline ordinary 'inline'
   functions, which turns every fixed-point multiply into a function call. Forcing
   always_inline on the codec's own inline functions restores that. */
#ifndef FDK_ESP_OPT_H
#define FDK_ESP_OPT_H

/* System headers first, so the redefinition below only affects codec code. */
#include <assert.h>
#include <ctype.h>
#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#pragma GCC optimize ("O2")
#pragma GCC diagnostic ignored "-Wnarrowing"
#pragma GCC diagnostic ignored "-Wcpp"
#pragma GCC diagnostic ignored "-Wattributes"
#define inline inline __attribute__((always_inline))

#endif
