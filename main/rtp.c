#include "rtp.h"
#include <esp_err.h>
#include <esp_log.h>
#include <esp_random.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <freertos/task.h>
#include <freertos/queue.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <string.h>
#include <endian.h>

#define RTP_PT_JPEG 26 /* From RFC1890 */
#define RTP_PT_OPUS 97 /* Dynamic */
#define RTP_JPEG_RESTART 0x40 /* From RFC2435 */
#define PACKET_SIZE 1300

#define RTCP_PT_SR 200
#define RTCP_PT_SDES 202
#define RTCP_SDES_CNAME 1
#define RTCP_SR_INTERVAL_US (5 * 1000 * 1000)

#define MAX_DESTINATIONS 8
/* Wi-Fi TX buffers may be momentarily exhausted when sending a burst of
 * packets, i.e. a large JPEG frame. Back off a tick and retry before
 * giving up on the packet. */
#define SEND_ENOMEM_RETRIES 50

/* Seconds between the NTP epoch (1900) and the Unix epoch (1970) */
#define NTP_UNIX_OFFSET 2208988800ULL

#if BYTE_ORDER != BIG_ENDIAN && BYTE_ORDER != LITTLE_ENDIAN
#error "Couldn't detect endianess"
#endif

#if BYTE_ORDER == BIG_ENDIAN
#define htobe24(x) (x)
#define be24toh(x) (x)
#else
#define htobe24(x) (((x) & 0xff) << 16 | ((x) & 0xff00) | (((x) & 0xff0000) >> 16))
#define be24toh(x) (((x) & 0xff0000) >> 16 | ((x) & 0xff00) | ((x) & 0xff) << 16)
#endif

/* RTP Header */
typedef struct {
#if BYTE_ORDER == BIG_ENDIAN
    uint8_t version:2;   /* Protocol version */
    uint8_t p:1;         /* Padding flag */
    uint8_t x:1;         /* Header extension flag */
    uint8_t cc:4;        /* CSRC count */
    uint8_t m:1;         /* Marker bit */
    uint8_t pt:7;        /* Payload type */
#else
    uint8_t cc:4;
    uint8_t x:1;
    uint8_t p:1;
    uint8_t version:2;
    uint8_t pt:7;
    uint8_t m:1;
#endif
    uint16_t seq;        /* Sequence number */
    uint32_t ts;         /* Timestamp */
    uint32_t ssrc;       /* Synchronization source */
    uint32_t csrc[0];    /* Optional CSRC list */
} __attribute__((packed)) rtp_hdr_t;

typedef struct {
#if BYTE_ORDER == BIG_ENDIAN
    uint32_t off:24;     /* Fragment byte offset */
    uint32_t tspec:8;    /* Type-specific field */
#else
    uint32_t tspec:8;
    uint32_t off:24;
#endif
    uint8_t type;        /* ID of JPEG decoder params */
    uint8_t q;           /* Quantization factor (or table ID) */
    uint8_t width;       /* Frame width in 8 pixel blocks */
    uint8_t height;      /* Frame height in 8 pixel blocks */
} __attribute__((packed)) jpeg_hdr_t;

typedef struct {
    uint8_t mbz;
    uint8_t precision;
    uint16_t length;
} __attribute__((packed)) jpeg_hdr_qtable_t;

/* RTCP Header */
typedef struct {
#if BYTE_ORDER == BIG_ENDIAN
    uint8_t version:2;   /* Protocol version */
    uint8_t p:1;         /* Padding flag */
    uint8_t count:5;     /* Reception report / source count */
#else
    uint8_t count:5;
    uint8_t p:1;
    uint8_t version:2;
#endif
    uint8_t pt;          /* Packet type */
    uint16_t length;     /* Length in 32-bit words minus one */
} __attribute__((packed)) rtcp_hdr_t;

typedef struct {
    rtcp_hdr_t hdr;
    uint32_t ssrc;
    uint32_t ntp_sec;
    uint32_t ntp_frac;
    uint32_t rtp_ts;
    uint32_t packet_count;
    uint32_t octet_count;
} __attribute__((packed)) rtcp_sr_t;

typedef enum {
    FRAME_TYPE_JPEG,
    FRAME_TYPE_OPUS,
} frame_type_t;

typedef struct {
    frame_type_t type;
    int64_t timestamp;
    const uint8_t *buffer;
    size_t length;
    union {
        struct {
            int width;
            int height;
        } jpeg;
    };
    rtp_frame_free_func_t free_func;
    void *free_ctx;
} frame_t;

typedef struct {
    uint16_t port; /* RTP port, RTCP is port + 1 */
    uint32_t clock_rate;
    uint32_t ssrc;
    int rtp_socket;
    int rtcp_socket;
    uint16_t seq;
    uint32_t packet_count;
    uint32_t octet_count;
} stream_t;

typedef struct {
    uint8_t in_use;
    rtp_stream_t stream;
    struct sockaddr_in rtp_addr;
    struct sockaddr_in rtcp_addr;
    uint32_t last_seen;
    int64_t next_sr;
} destination_t;

static const char *TAG = "RTP";
static const size_t video_queue_size = 10;
static const size_t audio_queue_size = 10;

static stream_t streams[RTP_STREAM_MAX] = {
    [RTP_STREAM_VIDEO] = { .port = 5004, .clock_rate = 90000 },
    [RTP_STREAM_AUDIO] = { .port = 5006, .clock_rate = 48000 },
};
static destination_t destinations[MAX_DESTINATIONS];
static SemaphoreHandle_t destinations_mutex;
static QueueHandle_t video_queue, audio_queue;
static SemaphoreHandle_t queue_semaphore;
/* Offset between esp_timer and wall-clock time, in microseconds. Both streams
 * derive their RTP timestamps from esp_timer, so RTCP SRs use a single fixed
 * mapping to keep them in sync regardless of later wall-clock adjustments */
static int64_t wallclock_offset;
/* Only for diagnostics, so we don't bother protecting the counters */
static rtp_stats_t stats;

/* Utilities */
static uint32_t rtp_timestamp(rtp_stream_t stream, int64_t time_us)
{
    uint32_t rate = streams[stream].clock_rate;

    /* Split to avoid overflowing when multiplying */
    return (time_us / 1000000) * rate + (time_us % 1000000) * rate / 1000000;
}

static int stream_has_destinations(rtp_stream_t stream)
{
    int i;

    /* An unlocked peek is good enough to decide whether to bother sending */
    for (i = 0; i < MAX_DESTINATIONS; i++)
    {
        if (destinations[i].in_use && destinations[i].stream == stream)
            return 1;
    }

    return 0;
}

static int sendto_retry(int sock, const void *buf, size_t len,
    const struct sockaddr_in *addr)
{
    int retries = 0;

    while (sendto(sock, buf, len, 0, (struct sockaddr *)addr, sizeof(*addr)) < 0)
    {
        if (errno != ENOMEM || retries++ == SEND_ENOMEM_RETRIES)
        {
            stats.send_errors++;
            return -1;
        }

        stats.enomem_retries++;
        vTaskDelay(1);
    }

    return 0;
}

static int send_packet(rtp_stream_t stream, const uint8_t *buf, size_t len)
{
    stream_t *s = &streams[stream];
    int i, ret = 0;

    xSemaphoreTake(destinations_mutex, portMAX_DELAY);
    for (i = 0; i < MAX_DESTINATIONS; i++)
    {
        destination_t *d = &destinations[i];

        if (!d->in_use || d->stream != stream)
            continue;

        if (sendto_retry(s->rtp_socket, buf, len, &d->rtp_addr))
            ret = -1;
    }
    xSemaphoreGive(destinations_mutex);

    s->packet_count++;
    s->octet_count += len - sizeof(rtp_hdr_t);

    return ret;
}

static int create_socket(uint16_t port)
{
    struct sockaddr_in addr = {
        .sin_family = AF_INET,
        .sin_port = htons(port),
        .sin_addr.s_addr = htonl(INADDR_ANY),
    };
    int sock;

    if ((sock = socket(AF_INET, SOCK_DGRAM, 0)) < 0)
    {
        ESP_LOGE(TAG, "Failed creating socket: %d (%m)", errno);
        return -1;
    }

    if (bind(sock, (struct sockaddr *)&addr, sizeof(addr)) < 0)
    {
        ESP_LOGE(TAG, "Failed binding to port %u: %d (%m)", port, errno);
        close(sock);
        return -1;
    }

    return sock;
}

/* JPEG */
static int parse_jpeg(frame_t *frame, uint8_t const **lqt, uint8_t const **cqt,
    uint8_t const **scan, size_t *len)
{
    const uint8_t *ptr = frame->buffer;

    while (ptr - frame->buffer < frame->length)
    {
        /* Make sure we're at the start of a sequence */
        if (ptr[0] != 0xff)
            return -1;

        switch (ptr[1])
        {
        case 0xd8: /* Start Of Image */
            ptr += 2; /* Skip segment code */
            break;
        case 0xdb: /* Define Quantization Table(s) */
            if (ptr[4] == 0)
                *lqt = ptr + 5;
            else if (ptr[4] == 1)
                *cqt = ptr + 5;
            /* segment code (2) + length(2) + destination (1) + 64 = 69 */
            ptr += 69;
            break;
        case 0xda: /* Start Of Scan */
            *scan = ptr + 2 + (ptr[2] << 8 | ptr[3]);
            *len = frame->length - (*scan - frame->buffer) - 2 /* EOI (2) */;
            return 0;
        case 0xc0: /* Start Of Frame (baseline DCT) */
        case 0xc4: /* Define Huffman Table(s) */
        case 0xe0: /* Application-specific 0 */
            ptr += 2 + (ptr[2] << 8 | ptr[3]);
            break;
        default:
            ESP_LOGE(TAG, "Got unhandled marker 0x%02x", ptr[1]);
            return -1;
        }
    }

    return 0;
}

/* Adapted from https://tools.ietf.org/html/rfc2435, appendix C */
static int rtp_send_jpeg_data(uint32_t ts, const uint8_t *jpeg_data,
    size_t len, uint8_t type, uint8_t typespec, int width, int height,
    uint8_t q, const uint8_t *lqt, const uint8_t *cqt)
{
    stream_t *s = &streams[RTP_STREAM_VIDEO];
    uint8_t packet_buf[PACKET_SIZE];
    rtp_hdr_t *rtp_hdr = (rtp_hdr_t *)packet_buf;
    jpeg_hdr_t *jpg_hdr = (jpeg_hdr_t *)((uint8_t *)rtp_hdr + sizeof(rtp_hdr_t));
    jpeg_hdr_qtable_t *qtbl_hdr = (jpeg_hdr_qtable_t *)((uint8_t *)jpg_hdr + sizeof(jpeg_hdr_t));
    uint8_t *ptr;
    size_t bytes_left = len;
    size_t data_len;
    int ret = 0;

    /* Initialize RTP header */
    rtp_hdr->version = 2;
    rtp_hdr->p = 0;
    rtp_hdr->x = 0;
    rtp_hdr->cc = 0;
    rtp_hdr->m = 0;
    rtp_hdr->pt = RTP_PT_JPEG;
    rtp_hdr->ts = htobe32(ts);
    rtp_hdr->ssrc = htobe32(s->ssrc);

    /* Initialize JPEG header */
    jpg_hdr->tspec = typespec;
    jpg_hdr->off = 0;
    jpg_hdr->type = type;
    jpg_hdr->q = q;
    jpg_hdr->width = width / 8;
    jpg_hdr->height = height / 8;

    /* Initialize quantization table header */
    if (q >= 128)
    {
        qtbl_hdr->mbz = 0;
        qtbl_hdr->precision = 0; /* This code uses 8 bit tables only */
        qtbl_hdr->length = htobe16(128); /* 2 64-byte tables */
    };

    while (bytes_left > 0)
    {
        if (q >= 128 && jpg_hdr->off == 0)
        {
            ptr = (uint8_t *)qtbl_hdr + sizeof(jpeg_hdr_qtable_t);
            memcpy(ptr, lqt, 64);
            ptr += 64;
            memcpy(ptr, cqt, 64);
            ptr += 64;
        }
        else
            ptr = (uint8_t *)jpg_hdr + sizeof(jpeg_hdr_t);

        data_len = PACKET_SIZE - (ptr - packet_buf);
        if (data_len >= bytes_left)
        {
            data_len = bytes_left;
            rtp_hdr->m = 1;
        }

        memcpy(ptr, jpeg_data + be24toh(jpg_hdr->off), data_len);
        rtp_hdr->seq = htobe16(s->seq++);

        /* Keep going on failure, other destinations may still be fine */
        if (send_packet(RTP_STREAM_VIDEO, packet_buf,
            (ptr - packet_buf) + data_len))
        {
            ret = -1;
        }

        jpg_hdr->off = htobe24(be24toh(jpg_hdr->off) + data_len);
        bytes_left -= data_len;
    }

    return ret;
}

static int rtp_send_jpeg_frame(frame_t *frame)
{
    const uint8_t *lqt = NULL, *cqt = NULL, *jpeg_data = NULL;
    size_t len = 0;
    uint8_t q = 128;

    if (parse_jpeg(frame, &lqt, &cqt, &jpeg_data, &len))
    {
        ESP_LOGE(TAG, "Failed parsing JPEG data");
        return -1;
    }

    /* Verify quantization table were found */
    if (!lqt || !cqt)
        q = 0;

    if (rtp_send_jpeg_data(rtp_timestamp(RTP_STREAM_VIDEO, frame->timestamp),
        jpeg_data, len, 0, 0, frame->jpeg.width, frame->jpeg.height, q, lqt,
        cqt))
    {
        stats.video_frames_dropped++;
        return -1;
    }

    stats.video_frames++;
    stats.video_bytes += frame->length;
    if (frame->length > stats.video_frame_max)
        stats.video_frame_max = frame->length;

    return 0;
}

/* Opus */
static int rtp_send_opus_frame(frame_t *frame)
{
    stream_t *s = &streams[RTP_STREAM_AUDIO];
    uint8_t packet_buf[PACKET_SIZE];
    rtp_hdr_t *rtp_hdr = (rtp_hdr_t *)packet_buf;

    if (frame->length > PACKET_SIZE - sizeof(*rtp_hdr))
    {
        ESP_LOGE(TAG, "Opus packet too long: %d", frame->length);
        return -1;
    }

    /* Initialize RTP header */
    rtp_hdr->version = 2;
    rtp_hdr->p = 0;
    rtp_hdr->x = 0;
    rtp_hdr->cc = 0;
    rtp_hdr->m = 1;
    rtp_hdr->pt = RTP_PT_OPUS;
    rtp_hdr->seq = htobe16(s->seq++);
    rtp_hdr->ts = htobe32(rtp_timestamp(RTP_STREAM_AUDIO, frame->timestamp));
    rtp_hdr->ssrc = htobe32(s->ssrc);

    memcpy(packet_buf + sizeof(*rtp_hdr), frame->buffer, frame->length);
    if (send_packet(RTP_STREAM_AUDIO, packet_buf,
        sizeof(*rtp_hdr) + frame->length))
    {
        return -1;
    }

    stats.audio_packets++;

    return 0;
}

/* RTCP */
static size_t rtcp_build_sr(rtp_stream_t stream, uint8_t *buf)
{
    static const char cname[] = "ipcam";
    stream_t *s = &streams[stream];
    rtcp_sr_t *sr = (rtcp_sr_t *)buf;
    rtcp_hdr_t *sdes;
    uint8_t *ptr;
    int64_t now = esp_timer_get_time();
    int64_t wallclock = now + wallclock_offset;
    size_t sdes_len;
    uint32_t ssrc;

    /* Sender report, no reception report blocks */
    sr->hdr.version = 2;
    sr->hdr.p = 0;
    sr->hdr.count = 0;
    sr->hdr.pt = RTCP_PT_SR;
    sr->hdr.length = htobe16(sizeof(*sr) / 4 - 1);
    sr->ssrc = htobe32(s->ssrc);
    sr->ntp_sec = htobe32(wallclock / 1000000 + NTP_UNIX_OFFSET);
    sr->ntp_frac = htobe32(((wallclock % 1000000) << 32) / 1000000);
    sr->rtp_ts = htobe32(rtp_timestamp(stream, now));
    sr->packet_count = htobe32(s->packet_count);
    sr->octet_count = htobe32(s->octet_count);

    /* Source description with CNAME, required in each compound packet */
    sdes = (rtcp_hdr_t *)(buf + sizeof(*sr));
    ptr = (uint8_t *)sdes + sizeof(*sdes);
    ssrc = htobe32(s->ssrc);
    memcpy(ptr, &ssrc, sizeof(ssrc));
    ptr += sizeof(ssrc);
    *ptr++ = RTCP_SDES_CNAME;
    *ptr++ = sizeof(cname) - 1;
    memcpy(ptr, cname, sizeof(cname) - 1);
    ptr += sizeof(cname) - 1;
    /* Terminating null item, padded to a 32-bit boundary */
    do {
        *ptr++ = 0;
    } while ((ptr - (uint8_t *)sdes) % 4);

    sdes_len = ptr - (uint8_t *)sdes;
    sdes->version = 2;
    sdes->p = 0;
    sdes->count = 1;
    sdes->pt = RTCP_PT_SDES;
    sdes->length = htobe16(sdes_len / 4 - 1);

    return sizeof(*sr) + sdes_len;
}

static void rtcp_handle_incoming(rtp_stream_t stream)
{
    uint8_t buf[256];
    struct sockaddr_in from;
    socklen_t from_len = sizeof(from);
    uint32_t now = esp_timer_get_time() / 1000000;
    int i;

    /* We don't parse receiver reports, they're only used as keep-alives */
    if (recvfrom(streams[stream].rtcp_socket, buf, sizeof(buf), MSG_DONTWAIT,
        (struct sockaddr *)&from, &from_len) < 0)
    {
        return;
    }

    xSemaphoreTake(destinations_mutex, portMAX_DELAY);
    for (i = 0; i < MAX_DESTINATIONS; i++)
    {
        destination_t *d = &destinations[i];

        if (d->in_use && d->stream == stream &&
            d->rtcp_addr.sin_addr.s_addr == from.sin_addr.s_addr &&
            d->rtcp_addr.sin_port == from.sin_port)
        {
            d->last_seen = now;
        }
    }
    xSemaphoreGive(destinations_mutex);
}

/* Clients may send packets to our RTP ports too, e.g., FFmpeg's NAT punching.
 * Unread packets hold on to Wi-Fi RX buffers, eventually starving the driver */
static void rtp_discard_incoming(rtp_stream_t stream)
{
    uint8_t buf[16];

    while (recv(streams[stream].rtp_socket, buf, sizeof(buf), MSG_DONTWAIT) >= 0);
}

static void rtcp_send_pending_reports(void)
{
    uint8_t buf[64];
    int64_t now = esp_timer_get_time();
    size_t len;
    int i;

    xSemaphoreTake(destinations_mutex, portMAX_DELAY);
    for (i = 0; i < MAX_DESTINATIONS; i++)
    {
        destination_t *d = &destinations[i];

        if (!d->in_use || now < d->next_sr)
            continue;

        len = rtcp_build_sr(d->stream, buf);
        sendto_retry(streams[d->stream].rtcp_socket, buf, len, &d->rtcp_addr);
        d->next_sr = now + RTCP_SR_INTERVAL_US;
    }
    xSemaphoreGive(destinations_mutex);
}

static void rtcp_task(void *pvParameter)
{
    struct timeval tv;
    fd_set fds;
    int i, max_fd;

    while (1)
    {
        FD_ZERO(&fds);
        max_fd = -1;
        for (i = 0; i < RTP_STREAM_MAX; i++)
        {
            FD_SET(streams[i].rtp_socket, &fds);
            FD_SET(streams[i].rtcp_socket, &fds);
            if (streams[i].rtp_socket > max_fd)
                max_fd = streams[i].rtp_socket;
            if (streams[i].rtcp_socket > max_fd)
                max_fd = streams[i].rtcp_socket;
        }

        tv.tv_sec = 0;
        tv.tv_usec = 250 * 1000;
        if (select(max_fd + 1, &fds, NULL, NULL, &tv) > 0)
        {
            for (i = 0; i < RTP_STREAM_MAX; i++)
            {
                if (FD_ISSET(streams[i].rtp_socket, &fds))
                    rtp_discard_incoming(i);
                if (FD_ISSET(streams[i].rtcp_socket, &fds))
                    rtcp_handle_incoming(i);
            }
        }

        rtcp_send_pending_reports();
    }

    vTaskDelete(NULL);
}

/* Streaming */
static void stream_task(void *pvParameter)
{
    frame_t frame;

    while (1)
    {
        if (xSemaphoreTake(queue_semaphore, portMAX_DELAY) != pdTRUE)
            continue;

        if (xQueueReceive(audio_queue, &frame, 0) != pdTRUE)
        {
            if (xQueueReceive(video_queue, &frame, 0) != pdTRUE)
                continue;
        }

        switch (frame.type)
        {
        case FRAME_TYPE_JPEG: rtp_send_jpeg_frame(&frame); break;
        case FRAME_TYPE_OPUS: rtp_send_opus_frame(&frame); break;
        }

        /* Free frame */
        if (frame.free_func)
            frame.free_func(frame.free_ctx);
    };

    vTaskDelete(NULL);
}

static int add_frame_to_queue(frame_t *frame)
{
    QueueHandle_t queue = NULL;
    rtp_stream_t stream = RTP_STREAM_VIDEO;

    switch (frame->type)
    {
    case FRAME_TYPE_JPEG:
        queue = video_queue;
        stream = RTP_STREAM_VIDEO;
        break;
    case FRAME_TYPE_OPUS:
        queue = audio_queue;
        stream = RTP_STREAM_AUDIO;
        break;
    };

    /* Nobody's listening, no need to queue */
    if (!stream_has_destinations(stream))
        goto Drop;

    if (xQueueSend(queue, frame, 0) != pdTRUE)
    {
        ESP_LOGE(TAG, "%s queue full!",
            frame->type == FRAME_TYPE_JPEG ? "Video" : "Audio");
        if (frame->type == FRAME_TYPE_JPEG)
            stats.video_frames_dropped++;
        goto Drop;
    }

    if (xSemaphoreGive(queue_semaphore) != pdTRUE)
    {
        ESP_LOGE(TAG, "Faile giving semaphore");
        return -1;
    }

    return 0;

Drop:
    if (frame->free_func)
        frame->free_func(frame->free_ctx);

    return 0;
}

int rtp_send_jpeg(int width, int height, const uint8_t *buffer, size_t length,
    int64_t timestamp, rtp_frame_free_func_t free_func, void *ctx)
{
    frame_t jpeg_frame = {
        .type = FRAME_TYPE_JPEG,
        .timestamp = timestamp,
        .buffer = buffer,
        .length = length,
        .jpeg = {
            .width = width,
            .height = height,
        },
        .free_func = free_func,
        .free_ctx = ctx,
    };

    return add_frame_to_queue(&jpeg_frame);
}

int rtp_send_opus(const uint8_t *buffer, size_t length, int64_t timestamp,
    rtp_frame_free_func_t free_func, void *ctx)
{
    frame_t opus_frame = {
        .type = FRAME_TYPE_OPUS,
        .timestamp = timestamp,
        .buffer = buffer,
        .length = length,
        .free_func = free_func,
        .free_ctx = ctx,
    };

    return add_frame_to_queue(&opus_frame);
}

/* Destinations */
int rtp_destination_add(rtp_stream_t stream, struct in_addr addr,
    uint16_t rtp_port, uint16_t rtcp_port)
{
    int i, id = -1;

    xSemaphoreTake(destinations_mutex, portMAX_DELAY);
    for (i = 0; i < MAX_DESTINATIONS; i++)
    {
        destination_t *d = &destinations[i];

        if (d->in_use)
            continue;

        memset(d, 0, sizeof(*d));
        d->stream = stream;
        d->rtp_addr.sin_family = AF_INET;
        d->rtp_addr.sin_addr = addr;
        d->rtp_addr.sin_port = htons(rtp_port);
        d->rtcp_addr = d->rtp_addr;
        d->rtcp_addr.sin_port = htons(rtcp_port);
        d->last_seen = esp_timer_get_time() / 1000000;
        /* Send an SR right away so the client can sync streams quickly */
        d->next_sr = 0;
        d->in_use = 1;
        id = i;
        break;
    }
    xSemaphoreGive(destinations_mutex);

    if (id < 0)
        ESP_LOGE(TAG, "No free destinations");

    return id;
}

void rtp_destination_remove(int id)
{
    if (id < 0 || id >= MAX_DESTINATIONS)
        return;

    xSemaphoreTake(destinations_mutex, portMAX_DELAY);
    destinations[id].in_use = 0;
    xSemaphoreGive(destinations_mutex);
}

uint32_t rtp_destination_last_seen_get(int id)
{
    uint32_t last_seen;

    if (id < 0 || id >= MAX_DESTINATIONS)
        return 0;

    xSemaphoreTake(destinations_mutex, portMAX_DELAY);
    last_seen = destinations[id].last_seen;
    xSemaphoreGive(destinations_mutex);

    return last_seen;
}

/* Stream information */
uint16_t rtp_stream_port_get(rtp_stream_t stream)
{
    return streams[stream].port;
}

uint32_t rtp_stream_ssrc_get(rtp_stream_t stream)
{
    return streams[stream].ssrc;
}

void rtp_stream_position_get(rtp_stream_t stream, uint16_t *seq,
    uint32_t *rtptime)
{
    *seq = streams[stream].seq;
    *rtptime = rtp_timestamp(stream, esp_timer_get_time());
}

void rtp_stats_get(rtp_stats_t *_stats, int reset)
{
    *_stats = stats;
    if (reset)
        memset(&stats, 0, sizeof(stats));
}

int rtp_initialize(void)
{
    struct timeval tv;
    int i;

    ESP_LOGD(TAG, "Initializing RTP");

    gettimeofday(&tv, NULL);
    wallclock_offset = (int64_t)tv.tv_sec * 1000000 + tv.tv_usec -
        esp_timer_get_time();

    for (i = 0; i < RTP_STREAM_MAX; i++)
    {
        streams[i].ssrc = esp_random();
        streams[i].seq = esp_random();
        streams[i].rtp_socket = create_socket(streams[i].port);
        streams[i].rtcp_socket = create_socket(streams[i].port + 1);

        if (streams[i].rtp_socket < 0 || streams[i].rtcp_socket < 0)
        {
            ESP_LOGE(TAG, "Failed creating sockets");
            return -1;
        }
    }

    if (!(destinations_mutex = xSemaphoreCreateMutex()))
    {
        ESP_LOGE(TAG, "Failed creating mutex");
        return -1;
    }

    video_queue = xQueueCreate(video_queue_size, sizeof(frame_t));
    audio_queue = xQueueCreate(audio_queue_size, sizeof(frame_t));

    if (!video_queue || !audio_queue)
    {
        ESP_LOGE(TAG, "Failed creating queues");
        return -1;
    }

    if (!(queue_semaphore = xSemaphoreCreateCounting(
        video_queue_size + audio_queue_size, 0)))
    {
        ESP_LOGE(TAG, "Failed creating semaphore");
        return -1;
    }

    if (xTaskCreatePinnedToCore(stream_task, "stream_task", 4096, NULL, 5,
        NULL, 1) != pdPASS)
    {
        ESP_LOGE(TAG, "Failed creating stream task");
        return -1;
    }

    /* Only does socket I/O (never touches flash), so its stack can live in
     * PSRAM, saving internal RAM */
    if (xTaskCreatePinnedToCoreWithCaps(rtcp_task, "rtcp_task", 3072, NULL, 4,
        NULL, 0, MALLOC_CAP_SPIRAM) != pdPASS)
    {
        ESP_LOGE(TAG, "Failed creating RTCP task");
        return -1;
    }

    return 0;
}
