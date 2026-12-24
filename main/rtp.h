#ifndef RTP_H
#define RTP_H

#include <stdint.h>
#include <stddef.h>
#include <lwip/sockets.h>

typedef enum {
    RTP_STREAM_VIDEO,
    RTP_STREAM_AUDIO,
    RTP_STREAM_MAX,
} rtp_stream_t;

typedef struct {
    uint32_t video_frames;
    uint32_t video_bytes;
    uint32_t video_frame_max;
    uint32_t video_frames_dropped;
    uint32_t audio_packets;
    uint32_t enomem_retries;
    uint32_t send_errors;
} rtp_stats_t;

typedef void (*rtp_frame_free_func_t)(void *ctx);

int rtp_send_jpeg(int width, int height, const uint8_t *buffer, size_t length,
    int64_t timestamp, rtp_frame_free_func_t free_func, void *ctx);
int rtp_send_opus(const uint8_t *buffer, size_t length, int64_t timestamp,
    rtp_frame_free_func_t free_func, void *ctx);

/* Destinations, i.e. RTSP clients that are currently playing */
int rtp_destination_add(rtp_stream_t stream, struct in_addr addr,
    uint16_t rtp_port, uint16_t rtcp_port);
void rtp_destination_remove(int id);
/* Last time (esp_timer seconds) an RTCP packet was received from destination */
uint32_t rtp_destination_last_seen_get(int id);

/* Stream information, needed for SETUP/PLAY responses */
uint16_t rtp_stream_port_get(rtp_stream_t stream);
uint32_t rtp_stream_ssrc_get(rtp_stream_t stream);
void rtp_stream_position_get(rtp_stream_t stream, uint16_t *seq,
    uint32_t *rtptime);

void rtp_stats_get(rtp_stats_t *stats, int reset);

int rtp_initialize(void);

#endif
