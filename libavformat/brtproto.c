#include "avformat.h"
#include "internal.h"
#include "url.h"

#include "libavutil/avstring.h"
#include "libavutil/fifo.h"
#include "libavutil/log.h"
#include "libavutil/opt.h"
#include "libavutil/time.h"

#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <pthread.h>
#include <unistd.h>

#include "brt_capi.h"

typedef struct BrtProtocolContext
{
    const AVClass *class;
    URLContext *hd;

} BrtProtocolContext;

static int brt_open(URLContext *h, const char *uri, int flags)
{
    int ret = 0;
    return ret;
}

static int brt_read(URLContext *h, unsigned char *buf, int size)
{
    int ret = 0;
    return ret;
}

static int brt_close(URLContext *h)
{
    int ret = 0;
    return ret;
}

static int brt_get_file_handle(URLContext *h)
{
    BrtProtocolContext *s = h->priv_data;
    return ffurl_get_file_handle(s->hd);
}

const URLProtocol ff_brt_protocol = {
    .name = "brt",
    .url_open = brt_open,
    .url_read = brt_read,
    .url_close = brt_close,
    .url_get_file_handle = brt_get_file_handle,
    .priv_data_size = sizeof(BrtProtocolContext),
    .flags = URL_PROTOCOL_FLAG_NETWORK,
};