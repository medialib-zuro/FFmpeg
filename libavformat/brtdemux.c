#include "avformat.h"
#include "internal.h"
#include "url.h"

#include "libavutil/avstring.h"
#include "libavutil/fifo.h"
#include "libavutil/log.h"
#include "libavutil/md5.h"
#include "libavutil/opt.h"
#include "libavutil/time.h"

#include <sys/prctl.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <pthread.h>
#include <unistd.h>

#include "brtdemux.h"
#include "brt_capi.h"

typedef struct BrtContext BrtContext;

typedef struct BrtPacket
{
    uint8_t *data;
    int pos;
    int size;
    BrtTimeInfo info;
} BrtPacket;

typedef struct BrtTrackContext
{
    int err;
    int index;
    int inited;
    int evfd;
    int epfd;
    int got_first_keyframe;

    int init_flags;
    uint8_t *key;
    uint8_t key_len;

    BrtPacket pkt_reading;
    AVFifo *pktlist;
    AVFormatContext *ctx;
    BrtContext *brt;
    pthread_t read_thread;
    pthread_mutex_t lock;

    struct AVMD5 *md5;
} BrtTrackContext;

struct BrtContext
{
    AVClass *av_class;
    int err;
    int inited;
    int timeout;
    uint64_t connectid;
    char *uri;

    char *decrypt_key;
    char *logfile;

    int n_target_tracks;
    int n_tracks;
    BrtTrackContext **tracks;

    AVFifo *avpktlist;

    MediaCB media_cb;
    AVFormatContext *ctx;
    pthread_mutex_t lock;
};

static int brt_probe(const AVProbeData *p)
{
    if (av_strstart(p->filename, "brt://", NULL))
        return AVPROBE_SCORE_MAX;
    return 0;
}

#define STREAM_FLAGS_NONE 0
#define STREAM_FLAGS_NOVIDEO (1 << 0)
#define STREAM_FLAGS_MULTIVIDEO (1 << 1)
#define STREAM_FLAGS_GOOSEDRM (1 << 2)
#define STREAM_FLAGS_MULTIDRM (1 << 3)
#define STREAM_FLAGS_NOFEC (1 << 4)

#define MB_FLAGS_NONE 0
#define MB_FLAGS_INIT (1 << 0)
#define MB_FLAGS_KEYFRAME (1 << 1)
#define MB_FLAGS_SPLITPOINT (1 << 2)

static int brt_recv_init(void *opaque, int64_t blockid, int tracks, int index, const uint8_t *data, int32_t size, int flags)
{
    BrtContext *brt = (BrtContext *)opaque;
    BrtTrackContext *track;
    struct epoll_event event;

    if (brt->inited)
    {
        av_log(brt->ctx, AV_LOG_ERROR, "tracks:%d index:%d reinit\n", tracks, index);
        goto error;
    }

    brt->n_target_tracks = tracks;

    track = av_mallocz(sizeof(BrtTrackContext));

    track->pktlist = av_fifo_alloc2(90, sizeof(BrtPacket), AV_FIFO_FLAG_AUTO_GROW);
    if (!track->pktlist)
    {
        av_log(brt->ctx, AV_LOG_ERROR, "tracks:%d index:%d failed alloc pkt list\n", tracks, index);
        goto error;
    }

    track->epfd = epoll_create(5);
    if (-1 == track->epfd)
    {
        av_log(brt->ctx, AV_LOG_ERROR, "tracks:%d index:%d failed create epoll\n", tracks, index);
        goto error;
    }
    track->evfd = eventfd(0, EFD_NONBLOCK | EFD_SEMAPHORE);
    if (-1 == track->evfd)
    {
        av_log(brt->ctx, AV_LOG_ERROR, "tracks:%d index:%d failed create epollfd\n", tracks, index);
        goto error;
    }
    track->md5 = av_md5_alloc();

    event.events = EPOLLIN;
    event.data.fd = track->evfd;
    if (epoll_ctl(track->epfd, EPOLL_CTL_ADD, track->evfd, &event) == -1)
    {
        av_log(brt->ctx, AV_LOG_ERROR, "tracks:%d index:%d failed epoll add\n", tracks, index);
        goto error;
    }
    av_log(brt->ctx, AV_LOG_VERBOSE,
           "[%ld] blockid:%ld tracks:%d index:%d flags:%d add epoll:%d fd:%d\n",
           av_gettime() / 1000, blockid, tracks, index, flags, track->epfd, track->evfd);

    track->index = index;
    track->brt = brt;
    track->init_flags = flags;
    if (brt->decrypt_key)
    {
        int size = ff_hex_to_data(NULL, brt->decrypt_key);
        if (size <= 0)
        {
            av_log(brt->ctx, AV_LOG_ERROR, "tracks:%d index:%d invalid decrypt hex key:%s\n", tracks, index, brt->decrypt_key);
            goto error;
        }

        track->key = av_malloc(size);
        track->key_len = size;
        ff_hex_to_data(track->key, brt->decrypt_key);
    }
    pthread_mutex_init(&track->lock, NULL);

    {
        BrtPacket pkt;

        pkt.data = av_memdup(data, size);
        pkt.pos = 0;
        pkt.size = size;
        pthread_mutex_lock(&track->lock);
        av_fifo_write(track->pktlist, &pkt, 1);
        pthread_mutex_unlock(&track->lock);
        eventfd_write(track->evfd, 1);
    }

    pthread_mutex_lock(&brt->lock);
    dynarray_add(&brt->tracks, &brt->n_tracks, track);
    if (brt->n_target_tracks == brt->n_tracks)
        brt->inited = 1;
    pthread_mutex_unlock(&brt->lock);

    return 0;
error:
    brt->err = 1;
    return 0;
}

static int brt_recv_data(void *opaque, int64_t blockid, int index, const uint8_t *data, int32_t size, int64_t timestamp, int64_t timegap, int flags)
{
    BrtContext *brt = (BrtContext *)opaque;
    BrtTrackContext *track;

    if (!opaque || !data || size <= 0)
    {
        av_log(brt->ctx, AV_LOG_ERROR, "tracks:%d index:%d invalid brt:%p data:%p size:%d\n", brt->n_tracks, index, opaque, data, size);
        goto error;
    }

    if (index >= brt->n_tracks)
    {
        av_log(brt->ctx, AV_LOG_ERROR, "tracks:%d invalid index:%d\n", brt->n_tracks, index);
        goto error;
    }

    av_log(brt->ctx, AV_LOG_VERBOSE, "tracks:%d index:%d blockid:%lu flags:%d data:%p size:%d \n", brt->n_tracks, index, blockid, flags, data, size);
    track = brt->tracks[index];

    /* if (track->md5)
    {
        char response[33];
        uint8_t checksum[16];
        response[32] = '\0';

        av_md5_init(track->md5);
        av_md5_sum(checksum, data, size);

        ff_data_to_hex(response, checksum, 16, 1);

        av_log(brt->ctx, AV_LOG_WARNING, "index:%d blockid:%lu md5:%s \n", index, blockid, response);
    }*/

    if (!track->got_first_keyframe && flags & MB_FLAGS_KEYFRAME) {
        track->got_first_keyframe = 1;
        av_log(brt->ctx, AV_LOG_INFO, "[%ld] blockid:%ld index:%d flags:%d got first key frame \n",
               av_gettime() / 1000, blockid, index, flags);
    }

    {
        BrtPacket pkt;
        pkt.data = av_memdup(data, size);
        pkt.pos = 0;
        pkt.size = size;
        pkt.info.blockid = blockid;
        pkt.info.timestamp = timestamp;
        pkt.info.timegap = timegap;
        pthread_mutex_lock(&track->lock);
        av_fifo_write(track->pktlist, &pkt, 1);
        pthread_mutex_unlock(&track->lock);
        eventfd_write(track->evfd, 1);
    }

    return 0;
error:
    brt->err = 1;
    return 0;
}

#define MAX_EVENTS 3
static int read_packet(void *opaque, uint8_t *buf, int bufsize)
{
    struct BrtTrackContext *track = (BrtTrackContext *)opaque;
    struct epoll_event events[MAX_EVENTS];
    int len = 0;
    eventfd_t count = 0;

    if (!track->pkt_reading.data)
    {
        int nfds = epoll_wait(track->epfd, events, MAX_EVENTS, -1);
        if (-1 == nfds)
        {
            av_log(NULL, AV_LOG_ERROR, "index:%d failed epoll wait\n", track->index);
            return -1;
        }

        for (int i = 0; i < nfds; i++)
        {
            if (events->data.fd == track->evfd)
            {
                eventfd_read(track->evfd, &count);
                pthread_mutex_lock(&track->lock);
                if (av_fifo_can_read(track->pktlist) > 0)
                {
                    av_fifo_read(track->pktlist, &track->pkt_reading, 1);
                }
                pthread_mutex_unlock(&track->lock);
            }
        }
    }

    if (track->pkt_reading.data)
    {
        len = FFMIN(track->pkt_reading.size - track->pkt_reading.pos, bufsize);
        memcpy(buf, track->pkt_reading.data + track->pkt_reading.pos, len);
        track->pkt_reading.pos += len;
        if (track->pkt_reading.pos >= track->pkt_reading.size)
        {
            av_freep(&track->pkt_reading.data);
            track->pkt_reading.pos = track->pkt_reading.size = 0;
        }
        return len;
    }

    return -1;
}

static void *track_read_thread(void *opaque)
{
    BrtTrackContext *track = (BrtTrackContext *)opaque;
    AVIOContext *avio_ctx = NULL;
    uint8_t *avio_ctx_buffer = NULL;
    size_t avio_ctx_buffer_size = 4096;
    int ret = 0;
    AVDictionary *options = NULL;
    AVPacket *pkt;

    {
        char thread_name[32];
        snprintf(thread_name, 32, "track%d", track->index);
        prctl(PR_SET_NAME, thread_name);
    }

    if (!(track->ctx = avformat_alloc_context()))
    {
        av_log(NULL, AV_LOG_ERROR, "index:%d failed alloc avformat\n", track->index);
        return NULL;
    }

    avio_ctx_buffer = av_malloc(avio_ctx_buffer_size);
    if (!avio_ctx_buffer)
    {
        av_log(NULL, AV_LOG_ERROR, "index:%d failed alloc avio buffer\n", track->index);
        return NULL;
    }
    avio_ctx = avio_alloc_context(avio_ctx_buffer, avio_ctx_buffer_size,
                                  0, track, &read_packet, NULL, NULL);
    if (!avio_ctx)
    {
        av_log(NULL, AV_LOG_ERROR, "index:%d failed alloc avio context\n", track->index);
        return NULL;
    }
    track->ctx->pb = avio_ctx;

    if (track->init_flags & STREAM_FLAGS_MULTIDRM && track->key && track->key_len > 0)
    {
        char key[33];
        ff_data_to_hex(key, track->key, track->key_len, 0);
        av_dict_set(&options, "decryption_key", key, 0);
    }

    ret = avformat_open_input(&track->ctx, NULL, NULL, &options);
    if (ret < 0)
    {
        av_log(NULL, AV_LOG_ERROR, "index:%d failed open input\n", track->index);
        return NULL;
    }

    ret = avformat_find_stream_info(track->ctx, NULL);
    if (ret < 0)
    {
        av_log(NULL, AV_LOG_ERROR, "index:%d failed find stream info\n", track->index);
        return NULL;
    }
    track->inited = 1;
    av_dump_format(track->ctx, track->index, track->brt->uri, 0);

    pkt = av_packet_alloc();
    while (!track->err)
    {
        ret = av_read_frame(track->ctx, pkt);
        if (ret < 0)
        {
            av_log(NULL, AV_LOG_ERROR, "index:%d failed frame\n", track->index);
            break;
        }

        pkt->stream_index = track->index;
        av_log(NULL, AV_LOG_VERBOSE, "st:%d blockid:%ld dts:%ld pts:%ld size:%d flags:%d\n",
               track->index,
               track->pkt_reading.info.blockid,
               pkt->dts,
               pkt->pts,
               pkt->size,
               pkt->flags);
        if (pkt->flags & AV_PKT_FLAG_KEY)
        {
            BrtTimeInfo *info = av_mallocz(sizeof(BrtTimeInfo));
            *info = track->pkt_reading.info;
            pkt->opaque = info;
            pkt->opaque_ref = av_buffer_create(pkt->opaque, sizeof(BrtTimeInfo), NULL, NULL, 0);
        }
        pthread_mutex_lock(&track->brt->lock);
        av_fifo_write(track->brt->avpktlist, pkt, 1);
        pthread_mutex_unlock(&track->brt->lock);
    }
    return NULL;
}

static int set_stream_info_from_input_stream(AVStream *st, AVStream *ist)
{
    int err;

    err = avcodec_parameters_copy(st->codecpar, ist->codecpar);
    if (err < 0)
        return err;

    avpriv_set_pts_info(st, ist->pts_wrap_bits, ist->time_base.num, ist->time_base.den);

    st->start_time = ist->start_time;
    st->time_base = ist->time_base;
    st->pts_wrap_bits = ist->pts_wrap_bits;
    st->r_frame_rate = ist->r_frame_rate;
    st->avg_frame_rate = ist->avg_frame_rate;

    // copy disposition
    st->disposition = ist->disposition;

    av_dict_copy(&st->metadata, ist->metadata, 0);

    // copy side data
    for (int i = 0; i < ist->nb_side_data; i++)
    {
        const AVPacketSideData *sd_src = &ist->side_data[i];
        uint8_t *dst_data;

        dst_data = av_stream_new_side_data(st, sd_src->type, sd_src->size);
        if (!dst_data)
            return AVERROR(ENOMEM);
        memcpy(dst_data, sd_src->data, sd_src->size);
    }

    return 0;
}

#define MAX_URL_SIZE 4096

static int brt_read_close(AVFormatContext *s)
{
    BrtContext *brt = s->priv_data;
    for (int i = 0; i < brt->n_tracks; i++)
    {
        BrtTrackContext *track = brt->tracks[i];
        if (!track)
            continue;
        track->err = 1;
        if (0 != track->read_thread)
            pthread_join(track->read_thread, NULL);
        av_freep(&track->key);
        if (track->ctx)
        {
            avformat_free_context(track->ctx);
            track->ctx = NULL;
        }
    }
    brt->n_tracks = 0;
    pthread_mutex_destroy(&brt->lock);
    av_freep(&brt->decrypt_key);
    av_freep(&brt->uri);
    av_fifo_freep(&brt->avpktlist);

    remove_brt_connect(brt->connectid);
    return 0;
}

static int brt_read_header(AVFormatContext *s)
{
    BrtContext *brt = s->priv_data;

    int ret = 0;
    char host[1024], proto[10], auth[1024];
    char path[MAX_URL_SIZE];
    int port = -1;
    int64_t start_time, now_time;

    pthread_mutex_init(&brt->lock, NULL);
    brt->uri = av_strdup(s->url);
    if (!brt->uri)
        return AVERROR(ENOMEM);

    av_url_split(proto, sizeof(proto), auth, sizeof(auth),
                 host, sizeof(host), &port,
                 path, sizeof(path), brt->uri);
    if (port < 0)
    {
        av_log(s, AV_LOG_ERROR, "%s invalid port\n", brt->uri);
        ret = AVERROR(EINVAL);
        goto finished;
    }

    start_time = av_gettime_relative();
    brt->ctx = s;
    brt->timeout = 30 * 1000000; // us
    brt->media_cb.init_callback = brt_recv_init;
    brt->media_cb.data_callback = brt_recv_data;
    brt->media_cb.opaque = brt;
    brt->avpktlist = av_fifo_alloc2(90, sizeof(AVPacket), AV_FIFO_FLAG_AUTO_GROW);
    if (!brt->avpktlist)
    {
        av_log(s, AV_LOG_ERROR, "%s failed alloc avpacket list\n", brt->uri);
        ret = AVERROR(ENOMEM);
        goto finished;
    }

    set_brt_log_file(brt->logfile);
    brt->connectid = add_brt_connect(path, host, port, "payloadtype=6", (int)start_time, &brt->media_cb);
    if (brt->connectid == UINT64_MAX)
    {
        av_log(s, AV_LOG_ERROR, "%s failed connect\n", brt->uri);
        ret = AVERROR(EINVAL);
        goto finished;
    }

    while (1)
    {
        int n_inited = 0;
        now_time = av_gettime_relative();
        if (now_time > start_time + brt->timeout)
        {
            av_log(s, AV_LOG_ERROR, "%s init timeout\n", brt->uri);
            ret = AVERROR(ETIMEDOUT);
            break;
        }
        if (0 == brt->inited)
        {
            av_usleep(10);
            continue;
        }
        for (int i = 0; i < brt->n_tracks; i++)
        {
            if (0 == brt->tracks[i]->read_thread)
                pthread_create(&brt->tracks[i]->read_thread, NULL, track_read_thread, (void *)brt->tracks[i]);

            if (brt->tracks[i]->inited)
                n_inited++;
        }
        if (n_inited == brt->n_tracks)
        {
            for (int i = 0; i < brt->n_tracks; i++)
            {
                avformat_new_stream(s, NULL);
                set_stream_info_from_input_stream(s->streams[i], brt->tracks[i]->ctx->streams[0]);
            }
            break;
        }
    }

finished:
    if (ret < 0)
        brt_read_close(s);

    return ret;
}

static int brt_read_packet(AVFormatContext *s, AVPacket *pkt)
{
    int ret = 0;
    BrtContext *brt = s->priv_data;

    while (1)
    {
        if (brt->err)
        {
            return AVERROR_EOF;
        }
        if (0 == av_fifo_can_read(brt->avpktlist))
        {
            if (ff_check_interrupt(&s->interrupt_callback))
                return AVERROR_EXIT;
            av_usleep(10);
        }

        pthread_mutex_lock(&brt->lock);
        ret = av_fifo_read(brt->avpktlist, pkt, 1);
        pthread_mutex_unlock(&brt->lock);
        if (ret < 0 || AVDISCARD_ALL == s->streams[pkt->stream_index]->discard)
            continue;

        av_log(brt, AV_LOG_VERBOSE, "st:%d dts:%ld pts:%ld size:%d flags:%d\n", pkt->stream_index, pkt->dts, pkt->pts, pkt->size, pkt->flags);
        break;
    }

    return 0;
}

#define OFFSET(x) offsetof(BrtContext, x)
#define DEC AV_OPT_FLAG_DECODING_PARAM
static const AVOption options[] = {
    {"timeout", "Set connect/read timeout", OFFSET(timeout), AV_OPT_TYPE_INT, {.i64 = 30}, 0, INT_MAX, DEC},
    {"key", "Set multidrm decrypt key", OFFSET(decrypt_key), AV_OPT_TYPE_STRING, {.str = NULL}, 0, 0, DEC},
    {"logfile", "Set brt log file", OFFSET(logfile), AV_OPT_TYPE_STRING, {.str = NULL}, 0, 0, DEC},
    {NULL},
};

static const AVClass ff_brt_demuxer_class = {
    .class_name = "brt demuxer",
    .item_name = av_default_item_name,
    .option = options,
    .version = LIBAVUTIL_VERSION_INT,
};

AVInputFormat ff_brt_demuxer = {
    .name = "brt",
    .long_name = NULL_IF_CONFIG_SMALL("brt"),
    .flags = AVFMT_NOFILE,
    .priv_class = &ff_brt_demuxer_class,
    .priv_data_size = sizeof(BrtContext),
    .read_probe = brt_probe,
    .read_header = brt_read_header,
    .read_packet = brt_read_packet,
    .read_close = brt_read_close,
    .extensions = "brt",
};
