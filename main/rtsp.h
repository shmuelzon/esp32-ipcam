#ifndef RTSP_H
#define RTSP_H

#include <stdint.h>

int rtsp_clients_playing_get(void);

int rtsp_initialize(uint16_t port, const char *name, int has_audio);

#endif
