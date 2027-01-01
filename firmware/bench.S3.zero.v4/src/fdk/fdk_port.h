/* ESP32 port: the sketch decides where the codec's heap buffers live. */
#ifndef FDK_PORT_H
#define FDK_PORT_H
#include <stddef.h>
void *fdk_port_calloc(size_t n, size_t size);
void  fdk_port_free(void *p);
#endif
