#ifndef BRT_COMPAT_H
#define BRT_COMPAT_H

#include "config.h"

#ifdef _WIN32

#include <stdint.h>

#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#define EPOLLIN       1
#define EPOLL_CTL_ADD 1

#define EFD_NONBLOCK  0x01
#define EFD_SEMAPHORE 0x02

typedef uint64_t eventfd_t;

struct epoll_event {
    uint32_t events;
    union epoll_data {
        void     *ptr;
        int       fd;
        uint32_t  u32;
        uint64_t  u64;
    } data;
};

#define BRT_COMPAT_MAX_FDS 64

typedef struct brt_compat_fd_entry {
    HANDLE handle;
    int    type;
} brt_compat_fd_entry_t;

static brt_compat_fd_entry_t brt_compat_fds[BRT_COMPAT_MAX_FDS];
static LONG brt_compat_fd_count = 0;

static inline int brt_compat_alloc_fd(HANDLE h, int type)
{
    LONG idx = InterlockedIncrement(&brt_compat_fd_count) - 1;
    if (idx >= BRT_COMPAT_MAX_FDS)
        return -1;
    brt_compat_fds[idx].handle = h;
    brt_compat_fds[idx].type   = type;
    return (int)idx;
}

static inline HANDLE brt_compat_get_handle(int fd)
{
    if (fd < 0 || fd >= (LONG)brt_compat_fd_count)
        return NULL;
    return brt_compat_fds[fd].handle;
}

static inline void brt_compat_close_fd(int fd)
{
    if (fd < 0 || fd >= (LONG)brt_compat_fd_count)
        return;
    if (brt_compat_fds[fd].handle) {
        CloseHandle(brt_compat_fds[fd].handle);
        brt_compat_fds[fd].handle = NULL;
    }
}

static inline int win_eventfd(int initval, int flags)
{
    HANDLE sem;
    int fd;
    (void)flags;
    sem = CreateSemaphoreA(NULL, (LONG)initval, LONG_MAX, NULL);
    if (!sem)
        return -1;
    fd = brt_compat_alloc_fd(sem, 1);
    if (fd < 0)
        CloseHandle(sem);
    return fd;
}

static inline int win_eventfd_write(int efd, eventfd_t value)
{
    HANDLE sem = brt_compat_get_handle(efd);
    if (!sem)
        return -1;
    ReleaseSemaphore(sem, (LONG)value, NULL);
    return 0;
}

static inline int win_eventfd_read(int efd, eventfd_t *value)
{
    HANDLE sem = brt_compat_get_handle(efd);
    if (!sem)
        return -1;
    WaitForSingleObject(sem, INFINITE);
    if (value)
        *value = 1;
    return 0;
}

static inline void win_eventfd_close(int efd)
{
    brt_compat_close_fd(efd);
}

typedef struct win_epoll_s {
    HANDLE wait_handles[BRT_COMPAT_MAX_FDS];
    int    wait_fds[BRT_COMPAT_MAX_FDS];
    int    nfds;
} win_epoll_t;

static inline int win_epoll_create(int size)
{
    win_epoll_t *ep;
    int fd;
    (void)size;
    ep = (win_epoll_t *)HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof(win_epoll_t));
    if (!ep)
        return -1;
    ep->nfds = 0;
    fd = brt_compat_alloc_fd((HANDLE)ep, 2);
    if (fd < 0)
        HeapFree(GetProcessHeap(), 0, ep);
    return fd;
}

static inline int win_epoll_ctl(int epfd, int op, int fd, struct epoll_event *event)
{
    HANDLE h;
    win_epoll_t *ep;
    HANDLE target;
    (void)event;
    h = brt_compat_get_handle(epfd);
    if (!h)
        return -1;
    ep = (win_epoll_t *)h;

    if (op == EPOLL_CTL_ADD) {
        if (ep->nfds >= BRT_COMPAT_MAX_FDS)
            return -1;
        target = brt_compat_get_handle(fd);
        if (!target)
            return -1;
        ep->wait_handles[ep->nfds] = target;
        ep->wait_fds[ep->nfds]     = fd;
        ep->nfds++;
    }
    return 0;
}

static inline int win_epoll_wait(int epfd, struct epoll_event *events, int maxevents, int timeout)
{
    HANDLE h;
    win_epoll_t *ep;
    DWORD ms, ret;
    int idx;
    (void)maxevents;
    h = brt_compat_get_handle(epfd);
    if (!h)
        return -1;
    ep = (win_epoll_t *)h;
    if (ep->nfds == 0)
        return -1;

    ms = (timeout < 0) ? INFINITE : (DWORD)timeout;
    ret = WaitForMultipleObjects((DWORD)ep->nfds, ep->wait_handles, FALSE, ms);

    if (ret < WAIT_OBJECT_0 + (DWORD)ep->nfds) {
        idx = (int)(ret - WAIT_OBJECT_0);
        events[0].events  = EPOLLIN;
        events[0].data.fd = ep->wait_fds[idx];
        if (brt_compat_fds[ep->wait_fds[idx]].type == 1)
            ReleaseSemaphore(ep->wait_handles[idx], 1, NULL);
        return 1;
    }

    if (ret == WAIT_TIMEOUT)
        return 0;

    return -1;
}

static inline void win_epoll_close(int epfd)
{
    HANDLE h = brt_compat_get_handle(epfd);
    if (!h)
        return;
    HeapFree(GetProcessHeap(), 0, h);
    if (epfd >= 0 && epfd < (LONG)brt_compat_fd_count)
        brt_compat_fds[epfd].handle = NULL;
}

#define eventfd(initval, flags)        win_eventfd(initval, flags)
#define eventfd_write(efd, val)        win_eventfd_write(efd, val)
#define eventfd_read(efd, val)         win_eventfd_read(efd, val)
#define eventfd_close(efd)             win_eventfd_close(efd)
#define epoll_create(size)             win_epoll_create(size)
#define epoll_ctl(epfd, op, fd, ev)    win_epoll_ctl(epfd, op, fd, ev)
#define epoll_wait(epfd, ev, mx, to)   win_epoll_wait(epfd, ev, mx, to)
#define epoll_close(epfd)              win_epoll_close(epfd)

#else

#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <unistd.h>

#define eventfd_close(fd)    close(fd)
#define epoll_close(fd)      close(fd)

#endif

#endif