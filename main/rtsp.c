#include "rtsp.h"
#include "rtp.h"
#include <esp_log.h>
#include <esp_random.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <lwip/sockets.h>
#include <ctype.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

/* A minimal RTSP (RFC 2326) server. Only RTP over UDP (unicast) is supported,
 * interleaved (RTP over the RTSP TCP connection) isn't. All clients share the
 * same RTP streams, so every client gets the same SSRCs and sequence numbers */

#define MAX_CLIENTS 4
#define REQUEST_BUF_SIZE 1024
#define RESPONSE_BUF_SIZE 1536
#define SESSION_TIMEOUT 60 /* Seconds */
#define MAX_URL_LEN 128

typedef struct {
    uint8_t setup;
    uint16_t rtp_port;
    uint16_t rtcp_port;
    int destination;
} track_t;

typedef struct {
    int sock;
    struct sockaddr_in peer;
    char buf[REQUEST_BUF_SIZE];
    size_t len;
    uint32_t session_id;
    uint8_t playing;
    uint32_t last_seen;
    track_t tracks[RTP_STREAM_MAX];
} client_t;

typedef struct {
    char method[16];
    char url[MAX_URL_LEN];
    int cseq;
    uint32_t session_id;
    uint8_t has_session;
    const char *transport;
    size_t transport_len;
} request_t;

static const char *TAG = "RTSP";
static const char *track_names[RTP_STREAM_MAX] = {
    [RTP_STREAM_VIDEO] = "trackID=0",
    [RTP_STREAM_AUDIO] = "trackID=1",
};

static client_t clients[MAX_CLIENTS];
static int listen_sock = -1;
static char *stream_name;
static int num_tracks;
static char response[RESPONSE_BUF_SIZE];

static uint32_t now_sec(void)
{
    return esp_timer_get_time() / 1000000;
}

/* Clients */
static void client_stop_playing(client_t *client)
{
    int i;

    for (i = 0; i < RTP_STREAM_MAX; i++)
    {
        if (client->tracks[i].destination >= 0)
            rtp_destination_remove(client->tracks[i].destination);
        client->tracks[i].destination = -1;
    }
    client->playing = 0;
}

static void client_reset_session(client_t *client)
{
    int i;

    client_stop_playing(client);
    client->session_id = 0;
    for (i = 0; i < RTP_STREAM_MAX; i++)
        client->tracks[i].setup = 0;
}

static void client_close(client_t *client)
{
    ESP_LOGI(TAG, "Client %s disconnected", inet_ntoa(client->peer.sin_addr));
    client_reset_session(client);
    close(client->sock);
    client->sock = -1;
}

static void client_accept(void)
{
    struct sockaddr_in peer;
    socklen_t len = sizeof(peer);
    int sock, i, opt = 1;

    if ((sock = accept(listen_sock, (struct sockaddr *)&peer, &len)) < 0)
        return;

    for (i = 0; i < MAX_CLIENTS; i++)
    {
        if (clients[i].sock < 0)
            break;
    }

    if (i == MAX_CLIENTS)
    {
        ESP_LOGW(TAG, "Too many clients, rejecting %s", inet_ntoa(peer.sin_addr));
        close(sock);
        return;
    }

    setsockopt(sock, IPPROTO_TCP, TCP_NODELAY, &opt, sizeof(opt));

    ESP_LOGI(TAG, "Client %s connected", inet_ntoa(peer.sin_addr));
    memset(&clients[i], 0, sizeof(clients[i]));
    clients[i].sock = sock;
    clients[i].peer = peer;
    clients[i].last_seen = now_sec();
    clients[i].tracks[RTP_STREAM_VIDEO].destination = -1;
    clients[i].tracks[RTP_STREAM_AUDIO].destination = -1;
}

static uint32_t client_last_seen(client_t *client)
{
    uint32_t last_seen = client->last_seen, t;
    int i;

    /* RTCP receiver reports count as keep-alives too */
    for (i = 0; i < RTP_STREAM_MAX; i++)
    {
        if (client->tracks[i].destination < 0)
            continue;

        t = rtp_destination_last_seen_get(client->tracks[i].destination);
        if (t > last_seen)
            last_seen = t;
    }

    return last_seen;
}

/* Request parsing */
static const char *header_get(const char *headers, const char *end,
    const char *name, size_t *len)
{
    size_t name_len = strlen(name);
    const char *line = headers, *eol;

    while (line < end)
    {
        if (!(eol = strstr(line, "\r\n")) || eol > end)
            eol = end;

        if ((size_t)(eol - line) > name_len && line[name_len] == ':' &&
            !strncasecmp(line, name, name_len))
        {
            line += name_len + 1;
            while (line < eol && isspace((unsigned char)*line))
                line++;
            *len = eol - line;
            return line;
        }

        line = eol + 2;
    }

    return NULL;
}

static int request_parse(const char *buf, const char *end, request_t *req)
{
    const char *value;
    size_t len;

    memset(req, 0, sizeof(*req));
    req->cseq = -1;

    if (sscanf(buf, "%15s %127s RTSP/1.0", req->method, req->url) != 2)
        return -1;

    if ((value = header_get(buf, end, "CSeq", &len)))
        req->cseq = atoi(value);

    if ((value = header_get(buf, end, "Session", &len)))
    {
        req->session_id = strtoul(value, NULL, 16);
        req->has_session = 1;
    }

    req->transport = header_get(buf, end, "Transport", &req->transport_len);

    return 0;
}

static int url_track_get(const char *url)
{
    const char *p = strstr(url, "trackID=");
    int track;

    if (!p)
        return -1;

    track = atoi(p + strlen("trackID="));
    if (track < 0 || track >= num_tracks)
        return -1;

    return track;
}

/* Base URL of the aggregate stream, always ending with a slash */
static void url_base_get(const char *url, char *base, size_t size)
{
    const char *track = strstr(url, "trackID=");
    size_t len = track ? (size_t)(track - url) : strlen(url);

    snprintf(base, size, "%.*s%s", (int)len, url,
        len && url[len - 1] == '/' ? "" : "/");
}

/* Responses */
static void send_response(client_t *client, const request_t *req,
    const char *status, const char *headers, const char *body)
{
    int len;

    len = snprintf(response, sizeof(response),
        "RTSP/1.0 %s\r\n"
        "CSeq: %d\r\n"
        "Server: ipcam\r\n",
        status, req->cseq);

    if (client->session_id)
    {
        len += snprintf(response + len, sizeof(response) - len,
            "Session: %08" PRIX32 ";timeout=%d\r\n", client->session_id,
            SESSION_TIMEOUT);
    }

    len += snprintf(response + len, sizeof(response) - len, "%s", headers ? : "");

    if (body)
    {
        len += snprintf(response + len, sizeof(response) - len,
            "Content-Length: %d\r\n\r\n%s", (int)strlen(body), body);
    }
    else
        len += snprintf(response + len, sizeof(response) - len, "\r\n");

    if (len >= sizeof(response))
    {
        ESP_LOGE(TAG, "Response too long");
        return;
    }

    if (send(client->sock, response, len, 0) < 0)
        ESP_LOGE(TAG, "Failed sending response: %d (%m)", errno);
}

static void handle_options(client_t *client, const request_t *req)
{
    send_response(client, req, "200 OK",
        "Public: OPTIONS, DESCRIBE, SETUP, PLAY, PAUSE, TEARDOWN, "
        "GET_PARAMETER, SET_PARAMETER\r\n", NULL);
}

static void handle_describe(client_t *client, const request_t *req)
{
    struct sockaddr_in local;
    socklen_t local_len = sizeof(local);
    char sdp[512], headers[MAX_URL_LEN + 64], base[MAX_URL_LEN + 1];
    int len;

    getsockname(client->sock, (struct sockaddr *)&local, &local_len);
    url_base_get(req->url, base, sizeof(base));

    len = snprintf(sdp, sizeof(sdp),
        "v=0\r\n"
        "o=- %" PRIu32 " 1 IN IP4 %s\r\n"
        "s=%s\r\n"
        "c=IN IP4 0.0.0.0\r\n"
        "t=0 0\r\n"
        "a=control:*\r\n"
        "a=range:npt=0-\r\n"
        "m=video 0 RTP/AVP 26\r\n"
        "a=rtpmap:26 JPEG/90000\r\n"
        "a=control:%s\r\n",
        esp_random(), inet_ntoa(local.sin_addr), stream_name,
        track_names[RTP_STREAM_VIDEO]);

    if (num_tracks > RTP_STREAM_AUDIO)
    {
        snprintf(sdp + len, sizeof(sdp) - len,
            "m=audio 0 RTP/AVP 97\r\n"
            "a=rtpmap:97 opus/48000/2\r\n"
            "a=control:%s\r\n",
            track_names[RTP_STREAM_AUDIO]);
    }

    snprintf(headers, sizeof(headers),
        "Content-Base: %s\r\n"
        "Content-Type: application/sdp\r\n", base);

    send_response(client, req, "200 OK", headers, sdp);
}

static void handle_setup(client_t *client, const request_t *req)
{
    char headers[192], transport[96];
    const char *p;
    int track, rtp_port = 0, rtcp_port = 0;
    uint16_t server_port;

    if ((track = url_track_get(req->url)) < 0)
    {
        send_response(client, req, "404 Not Found", NULL, NULL);
        return;
    }

    if (!req->transport)
    {
        send_response(client, req, "400 Bad Request", NULL, NULL);
        return;
    }

    snprintf(transport, sizeof(transport), "%.*s", (int)req->transport_len,
        req->transport);

    /* Only unicast RTP over UDP is supported */
    if (strncmp(transport, "RTP/AVP", 7) || !strncmp(transport, "RTP/AVP/TCP", 11)
        || strstr(transport, "multicast") || strstr(transport, "interleaved")
        || !(p = strstr(transport, "client_port=")))
    {
        send_response(client, req, "461 Unsupported Transport", NULL, NULL);
        return;
    }

    if (sscanf(p, "client_port=%d-%d", &rtp_port, &rtcp_port) < 1 ||
        rtp_port <= 0 || rtp_port > 65535)
    {
        send_response(client, req, "461 Unsupported Transport", NULL, NULL);
        return;
    }
    if (rtcp_port <= 0 || rtcp_port > 65535)
        rtcp_port = rtp_port + 1;

    if (req->has_session && req->session_id != client->session_id)
    {
        send_response(client, req, "454 Session Not Found", NULL, NULL);
        return;
    }

    if (!client->session_id)
        client->session_id = esp_random() ? : 1;

    client->tracks[track].setup = 1;
    client->tracks[track].rtp_port = rtp_port;
    client->tracks[track].rtcp_port = rtcp_port;

    server_port = rtp_stream_port_get(track);
    snprintf(headers, sizeof(headers),
        "Transport: RTP/AVP;unicast;client_port=%d-%d;server_port=%u-%u;"
        "ssrc=%08" PRIX32 "\r\n",
        rtp_port, rtcp_port, server_port, server_port + 1,
        rtp_stream_ssrc_get(track));

    send_response(client, req, "200 OK", headers, NULL);
}

static int session_valid(client_t *client, const request_t *req)
{
    if (!client->session_id || !req->has_session ||
        req->session_id != client->session_id)
    {
        send_response(client, req, "454 Session Not Found", NULL, NULL);
        return 0;
    }

    return 1;
}

static void handle_play(client_t *client, const request_t *req)
{
    char headers[64 + RTP_STREAM_MAX * (MAX_URL_LEN + 64)];
    char base[MAX_URL_LEN + 1];
    int len, i, first = 1;
    uint16_t seq;
    uint32_t rtptime;

    if (!session_valid(client, req))
        return;

    url_base_get(req->url, base, sizeof(base));
    len = snprintf(headers, sizeof(headers), "Range: npt=0.000-\r\nRTP-Info: ");

    for (i = 0; i < num_tracks; i++)
    {
        track_t *t = &client->tracks[i];

        if (!t->setup)
            continue;

        rtp_stream_position_get(i, &seq, &rtptime);
        if (t->destination < 0)
        {
            t->destination = rtp_destination_add(i, client->peer.sin_addr,
                t->rtp_port, t->rtcp_port);
        }

        len += snprintf(headers + len, sizeof(headers) - len,
            "%surl=%s%s;seq=%u;rtptime=%" PRIu32, first ? "" : ",", base,
            track_names[i], seq, rtptime);
        first = 0;
    }
    snprintf(headers + len, sizeof(headers) - len, "\r\n");

    if (first)
    {
        send_response(client, req, "455 Method Not Valid in This State", NULL,
            NULL);
        return;
    }

    ESP_LOGI(TAG, "Client %s playing", inet_ntoa(client->peer.sin_addr));
    client->playing = 1;
    send_response(client, req, "200 OK", headers, NULL);
}

static void handle_pause(client_t *client, const request_t *req)
{
    if (!session_valid(client, req))
        return;

    client_stop_playing(client);
    send_response(client, req, "200 OK", NULL, NULL);
}

static void handle_teardown(client_t *client, const request_t *req)
{
    if (!session_valid(client, req))
        return;

    send_response(client, req, "200 OK", NULL, NULL);
    client_reset_session(client);
}

static void handle_request(client_t *client, const char *buf, const char *end)
{
    request_t req;

    if (request_parse(buf, end, &req))
    {
        ESP_LOGW(TAG, "Failed parsing request");
        send_response(client, &req, "400 Bad Request", NULL, NULL);
        return;
    }

    ESP_LOGD(TAG, "%s %s (CSeq %d)", req.method, req.url, req.cseq);
    client->last_seen = now_sec();

    if (!strcmp(req.method, "OPTIONS"))
        handle_options(client, &req);
    else if (!strcmp(req.method, "DESCRIBE"))
        handle_describe(client, &req);
    else if (!strcmp(req.method, "SETUP"))
        handle_setup(client, &req);
    else if (!strcmp(req.method, "PLAY"))
        handle_play(client, &req);
    else if (!strcmp(req.method, "PAUSE"))
        handle_pause(client, &req);
    else if (!strcmp(req.method, "TEARDOWN"))
        handle_teardown(client, &req);
    else if (!strcmp(req.method, "GET_PARAMETER") ||
        !strcmp(req.method, "SET_PARAMETER"))
    {
        /* Used as keep-alives */
        send_response(client, &req, "200 OK", NULL, NULL);
    }
    else
        send_response(client, &req, "501 Not Implemented", NULL, NULL);
}

static void client_read(client_t *client)
{
    char *end;
    const char *cl;
    size_t header_len, body_len, cl_len;
    int len;

    len = recv(client->sock, client->buf + client->len,
        sizeof(client->buf) - client->len - 1, 0);
    if (len <= 0)
    {
        client_close(client);
        return;
    }
    client->len += len;
    client->buf[client->len] = '\0';

    /* Handle all complete requests in the buffer */
    while ((end = strstr(client->buf, "\r\n\r\n")))
    {
        header_len = end - client->buf + 4;
        body_len = 0;
        if ((cl = header_get(client->buf, end, "Content-Length", &cl_len)))
            body_len = atoi(cl);

        /* Wait for the rest of the body, which we ignore anyway */
        if (header_len + body_len > client->len)
            break;

        handle_request(client, client->buf, end);
        if (client->sock < 0)
            return;

        client->len -= header_len + body_len;
        memmove(client->buf, client->buf + header_len + body_len, client->len);
        client->buf[client->len] = '\0';
    }

    if (client->len == sizeof(client->buf) - 1)
    {
        ESP_LOGE(TAG, "Request too large, dropping client");
        client_close(client);
    }
}

static void rtsp_task(void *pvParameter)
{
    struct timeval tv;
    fd_set fds;
    int i, max_fd;
    uint32_t now, last_seen;

    while (1)
    {
        FD_ZERO(&fds);
        FD_SET(listen_sock, &fds);
        max_fd = listen_sock;
        for (i = 0; i < MAX_CLIENTS; i++)
        {
            if (clients[i].sock < 0)
                continue;

            FD_SET(clients[i].sock, &fds);
            if (clients[i].sock > max_fd)
                max_fd = clients[i].sock;
        }

        tv.tv_sec = 1;
        tv.tv_usec = 0;
        if (select(max_fd + 1, &fds, NULL, NULL, &tv) > 0)
        {
            if (FD_ISSET(listen_sock, &fds))
                client_accept();

            for (i = 0; i < MAX_CLIENTS; i++)
            {
                if (clients[i].sock >= 0 && FD_ISSET(clients[i].sock, &fds))
                    client_read(&clients[i]);
            }
        }

        /* Drop clients that silently went away */
        now = now_sec();
        for (i = 0; i < MAX_CLIENTS; i++)
        {
            if (clients[i].sock < 0)
                continue;

            /* RTCP may have been received after we sampled the time */
            last_seen = client_last_seen(&clients[i]);
            if (now > last_seen && now - last_seen > SESSION_TIMEOUT)
            {
                ESP_LOGW(TAG, "Client %s timed out",
                    inet_ntoa(clients[i].peer.sin_addr));
                client_close(&clients[i]);
            }
        }
    }

    vTaskDelete(NULL);
}

int rtsp_clients_playing_get(void)
{
    int i, count = 0;

    for (i = 0; i < MAX_CLIENTS; i++)
    {
        if (clients[i].sock >= 0 && clients[i].playing)
            count++;
    }

    return count;
}

int rtsp_initialize(uint16_t port, const char *name, int has_audio)
{
    struct sockaddr_in addr = {
        .sin_family = AF_INET,
        .sin_port = htons(port),
        .sin_addr.s_addr = htonl(INADDR_ANY),
    };
    int i, opt = 1;

    ESP_LOGI(TAG, "Initializing RTSP server on port %u", port);

    stream_name = strdup(name);
    num_tracks = has_audio ? 2 : 1;
    for (i = 0; i < MAX_CLIENTS; i++)
        clients[i].sock = -1;

    if ((listen_sock = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP)) < 0)
    {
        ESP_LOGE(TAG, "Failed creating socket: %d (%m)", errno);
        return -1;
    }

    setsockopt(listen_sock, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));

    if (bind(listen_sock, (struct sockaddr *)&addr, sizeof(addr)) < 0 ||
        listen(listen_sock, 2) < 0)
    {
        ESP_LOGE(TAG, "Failed listening on port %u: %d (%m)", port, errno);
        close(listen_sock);
        listen_sock = -1;
        return -1;
    }

    /* Only does socket I/O (never touches flash), so its stack can live in
     * PSRAM, saving internal RAM */
    if (xTaskCreatePinnedToCoreWithCaps(rtsp_task, "rtsp_task", 4096, NULL, 5,
        NULL, 0, MALLOC_CAP_SPIRAM) != pdPASS)
    {
        ESP_LOGE(TAG, "Failed creating RTSP task");
        return -1;
    }

    return 0;
}
