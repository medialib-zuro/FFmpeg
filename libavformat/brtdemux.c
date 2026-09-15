#include "config.h"
#include "avformat.h"
#include "internal.h"
#include "url.h"

#include "libavutil/avstring.h"
#include "libavutil/fifo.h"
#include "libavutil/log.h"
#include "libavutil/md5.h"
#include "libavutil/opt.h"
#include "libavutil/time.h"

#include "brt_compat.h"
#ifndef _WIN32
#include <sys/prctl.h>
#endif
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
    int exit;
    int index;
    int inited;
    int evfd;
    int epfd;
    int got_first_keyframe;

    int init_flags;
    uint8_t *key;
    uint8_t key_len;

    BrtPacket pkt_reading;
    AVPacket peek_pkt;
    AVFifo *brtpktlist;
    AVFifo *avpktlist;
    AVFormatContext *ctx;
    BrtContext *brt;
    pthread_t read_thread;
    pthread_mutex_t lock;

    struct AVMD5 *md5;
} BrtTrackContext;

struct BrtContext
{
    AVClass *av_class;
    int exit;
    int inited;
    int timeout;
    uint64_t connectid;
    char *uri;

    char *decrypt_key;
    char *logfile;

    int n_target_tracks;
    int n_tracks;
    BrtTrackContext **tracks;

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
        av_log(brt->ctx, AV_LOG_ERROR, "track:%d/%d reinit\n", index, tracks);
        return 1; // goto error;
    }

    brt->n_target_tracks = tracks;

    track = av_mallocz(sizeof(BrtTrackContext));

    track->brtpktlist = av_fifo_alloc2(90, sizeof(BrtPacket), AV_FIFO_FLAG_AUTO_GROW);
    if (!track->brtpktlist)
    {
        av_log(brt->ctx, AV_LOG_ERROR, "track:%d/%d failed alloc brt pkt list\n", index, tracks);
        goto error;
    }
    track->avpktlist = av_fifo_alloc2(90, sizeof(AVPacket), AV_FIFO_FLAG_AUTO_GROW);
    if (!track->avpktlist)
    {
        av_log(brt->ctx, AV_LOG_ERROR, "track:%d/%d failed alloc avpkt list\n", index, tracks);
        goto error;
    }

    track->epfd = epoll_create(5);
    if (-1 == track->epfd)
    {
        av_log(brt->ctx, AV_LOG_ERROR, "track:%d/%d failed create epoll\n", index, tracks);
        goto error;
    }
    track->evfd = eventfd(0, EFD_NONBLOCK | EFD_SEMAPHORE);
    if (-1 == track->evfd)
    {
        av_log(brt->ctx, AV_LOG_ERROR, "track:%d/%d failed create epollfd\n", index, tracks);
        goto error;
    }
    track->md5 = av_md5_alloc();

    event.events = EPOLLIN;
    event.data.fd = track->evfd;
    if (epoll_ctl(track->epfd, EPOLL_CTL_ADD, track->evfd, &event) == -1)
    {
        av_log(brt->ctx, AV_LOG_ERROR, "track:%d/%d failed epoll add\n", index, tracks);
        goto error;
    }
    av_log(brt->ctx, AV_LOG_INFO,
           "[%"PRId64"] init blockid:%"PRId64" track:%d/%d flags:%d add epoll:%d fd:%d\n",
           av_gettime() / 1000, blockid, index, tracks, flags, track->epfd, track->evfd);

    track->index = index;
    track->brt = brt;
    track->init_flags = flags;
    if (brt->decrypt_key)
    {
        int size = ff_hex_to_data(NULL, brt->decrypt_key);
        if (size <= 0)
        {
            av_log(brt->ctx, AV_LOG_ERROR, "track:%d/%d invalid decrypt hex key:%s\n", index, tracks, brt->decrypt_key);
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
        av_fifo_write(track->brtpktlist, &pkt, 1);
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
    brt->exit = 1;
    return 0;
}

static int brt_recv_data(void *opaque, int64_t blockid, int index, const uint8_t *data, int32_t size, int64_t timestamp, int64_t timegap, int flags)
{
    BrtContext *brt = (BrtContext *)opaque;
    BrtTrackContext *track;

    if (!opaque || !data || size <= 0)
    {
        av_log(brt->ctx, AV_LOG_ERROR, "track:%d/%d invalid brt:%p data:%p size:%d\n", index, brt->n_tracks, opaque, data, size);
        goto error;
    }

    if (index >= brt->n_tracks)
    {
        av_log(brt->ctx, AV_LOG_ERROR, "track:%d/%d invalid\n", index, brt->n_tracks);
        goto error;
    }

    av_log(brt->ctx, AV_LOG_VERBOSE, "track:%d/%d blockid:%"PRId64" flags:%d data:%p size:%d \n", index, brt->n_tracks, blockid, flags, data, size);
    track = brt->tracks[index];

    /* if (track->md5)
    {
        char response[33];
        uint8_t checksum[16];
        response[32] = '\0';

        av_md5_init(track->md5);
        av_md5_sum(checksum, data, size);

        ff_data_to_hex(response, checksum, 16, 1);

        av_log(brt->ctx, AV_LOG_WARNING, "track:%d blockid:%"PRId64" md5:%s \n", index, blockid, response);
    }*/

    if (!track->got_first_keyframe && flags & MB_FLAGS_KEYFRAME) {
        track->got_first_keyframe = 1;
        av_log(brt->ctx, AV_LOG_INFO, "[%"PRId64"] blockid:%"PRId64" track:%d flags:%d got first key frame \n",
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
        av_fifo_write(track->brtpktlist, &pkt, 1);
        pthread_mutex_unlock(&track->lock);
        eventfd_write(track->evfd, 1);
    }

    return 0;
error:
    brt->exit = 1;
    return 0;
}

#define MAX_EVENTS 3
static int track_read_packet(void *opaque, uint8_t *buf, int bufsize)
{
    struct BrtTrackContext *track = (BrtTrackContext *)opaque;
    struct epoll_event events[MAX_EVENTS];
    int len = 0;
    eventfd_t count = 0;

    if (track->exit) return AVERROR_EOF;

    if (!track->pkt_reading.data)
    {
        int nfds = epoll_wait(track->epfd, events, MAX_EVENTS, -1);
        if (-1 == nfds)
        {
            av_log(NULL, AV_LOG_ERROR, "track:%d failed epoll wait\n", track->index);
            return -1;
        }

        for (int i = 0; i < nfds; i++)
        {
            if (events->data.fd == track->evfd)
            {
                eventfd_read(track->evfd, &count);
                pthread_mutex_lock(&track->lock);
                if (av_fifo_can_read(track->brtpktlist) > 0)
                {
                    av_fifo_read(track->brtpktlist, &track->pkt_reading, 1);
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
#ifndef _WIN32
        prctl(PR_SET_NAME, thread_name);
#else
        {
            typedef HRESULT(WINAPI * SetThreadDescription_t)(HANDLE, PCWSTR);
            SetThreadDescription_t pSetThreadDescription =
                (SetThreadDescription_t)GetProcAddress(GetModuleHandleA("kernel32.dll"), "SetThreadDescription");
            if (pSetThreadDescription) {
                wchar_t wname[32];
                MultiByteToWideChar(CP_ACP, 0, thread_name, -1, wname, 32);
                pSetThreadDescription(GetCurrentThread(), wname);
            }
        }
#endif
    }

    if (!(track->ctx = avformat_alloc_context()))
    {
        av_log(NULL, AV_LOG_ERROR, "track:%d failed alloc avformat\n", track->index);
        return NULL;
    }

    avio_ctx_buffer = av_malloc(avio_ctx_buffer_size);
    if (!avio_ctx_buffer)
    {
        av_log(NULL, AV_LOG_ERROR, "track:%d failed alloc avio buffer\n", track->index);
        return NULL;
    }
    avio_ctx = avio_alloc_context(avio_ctx_buffer, avio_ctx_buffer_size,
                                  0, track, &track_read_packet, NULL, NULL);
    if (!avio_ctx)
    {
        av_log(NULL, AV_LOG_ERROR, "track:%d failed alloc avio context\n", track->index);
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
        av_log(NULL, AV_LOG_ERROR, "track:%d failed open input\n", track->index);
        return NULL;
    }

    ret = avformat_find_stream_info(track->ctx, NULL);
    if (ret < 0)
    {
        av_log(NULL, AV_LOG_ERROR, "track:%d failed find stream info\n", track->index);
        return NULL;
    }
    track->inited = 1;
    av_dump_format(track->ctx, track->index, track->brt->uri, 0);

    pkt = av_packet_alloc();
    while (!track->exit)
    {
        ret = av_read_frame(track->ctx, pkt);
        if (ret < 0)
        {
            if (!track->exit)
                av_log(NULL, AV_LOG_ERROR, "track:%d read error:%s\n", track->index, av_err2str(ret));
            break;
        }

        pkt->stream_index = track->index;
        av_log(NULL, AV_LOG_VERBOSE, "st:%d blockid:%"PRId64" dts:%"PRId64" pts:%"PRId64" size:%d flags:%d\n",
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
        av_fifo_write(track->avpktlist, pkt, 1);
        pthread_mutex_unlock(&track->brt->lock);
    }
    return NULL;
}

static int set_stream_info_from_input_stream(AVStream *st, AVStream *ist)
{
    int ret;

    ret = avcodec_parameters_copy(st->codecpar, ist->codecpar);
    if (ret < 0)
        return ret;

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

    brt->exit = 1;
    remove_brt_connect(brt->connectid);

    for (int i = 0; i < brt->n_tracks; i++)
    {
        BrtTrackContext *track = brt->tracks[i];
        if (!track)
            continue;
        track->exit = 1;
        if (track->evfd != -1)
            eventfd_write(track->evfd, 1);
        if (0 != track->read_thread)
            pthread_join(track->read_thread, NULL);
        av_freep(&track->key);
        if (track->ctx)
        {
            avformat_free_context(track->ctx);
            track->ctx = NULL;
        }
        if (track->evfd != -1)
            eventfd_close(track->evfd);
        if (track->epfd != -1)
            epoll_close(track->epfd);
        av_fifo_freep2(&track->brtpktlist);
        av_fifo_freep2(&track->avpktlist);
    }
    brt->n_tracks = 0;
    pthread_mutex_destroy(&brt->lock);
    av_freep(&brt->decrypt_key);
    av_freep(&brt->uri);

    return 0;
}

static int brt_read_header(AVFormatContext *s)
{
    BrtContext *brt = s->priv_data;

    int ret = 0;
    char host[1024], proto[10], auth[1024];
    char path[MAX_URL_SIZE];
    int port = -1;
    int64_t start_time;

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
    brt->media_cb.init_callback = brt_recv_init;
    brt->media_cb.data_callback = brt_recv_data;
    brt->media_cb.opaque = brt;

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
        if (ff_check_interrupt(&s->interrupt_callback))
            break;
        if (brt->timeout > 0 && av_gettime_relative() > start_time + brt->timeout)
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
    int min_trackid = -1;
    int64_t min_dts = INT64_MAX;
    BrtContext *brt = s->priv_data;
    BrtTrackContext *track;

    while (1)
    {
        if (brt->exit)
        {
            return AVERROR_EOF;
        }

        min_trackid = -1;
        min_dts = INT64_MAX;

        pthread_mutex_lock(&brt->lock);
        for (int i = 0; i < brt->n_tracks; i++)
        {
            track = brt->tracks[i];
            if (track->peek_pkt.data)
            {
                if (track->peek_pkt.dts < min_dts)
                {
                    min_dts = track->peek_pkt.dts;
                    min_trackid = i;
                }
            }
            else if (av_fifo_can_read(track->avpktlist) > 0)
            {
                av_fifo_read(track->avpktlist, &track->peek_pkt, 1);
                if (track->peek_pkt.dts < min_dts)
                {
                    min_dts = track->peek_pkt.dts;
                    min_trackid = i;
                }
            } else {
                min_trackid = -1;
                break;
            }
        }
        pthread_mutex_unlock(&brt->lock);

        if (min_trackid < 0)
        {
            if (ff_check_interrupt(&s->interrupt_callback))
                return AVERROR_EXIT;
            av_usleep(10);
            continue;
        }

        track = brt->tracks[min_trackid];
        av_packet_ref(pkt, &track->peek_pkt);
        av_packet_unref(&track->peek_pkt);
        if (AVDISCARD_ALL == s->streams[pkt->stream_index]->discard)
            continue;

        av_log(brt, AV_LOG_VERBOSE, "st:%d dts:%"PRId64" pts:%"PRId64" size:%d flags:%d\n",
               pkt->stream_index, pkt->dts, pkt->pts, pkt->size, pkt->flags);
        break;
    }

    return 0;
}

#define OFFSET(x) offsetof(BrtContext, x)
#define DEC AV_OPT_FLAG_DECODING_PARAM
static const AVOption options[] = {
    {"timeout", "Set connect/read timeout", OFFSET(timeout), AV_OPT_TYPE_INT, {.i64 = 0}, 0, INT_MAX, DEC},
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