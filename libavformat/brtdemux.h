#ifndef BRT_DEMUX_H
#define BRT_DEMUX_H
#include <stdint.h>

typedef struct BrtTimeInfo
{
    int64_t blockid;
    int64_t timestamp;
    int64_t timegap;
} BrtTimeInfo;

#endif // BRT_DEMUX_H