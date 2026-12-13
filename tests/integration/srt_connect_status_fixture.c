/* Present the intermediate status from #49 once, after a real handshake. */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <stdatomic.h>
#include <unistd.h>
#include <srt/srt.h>

SRT_SOCKSTATUS
srt_getsockstate(SRTSOCKET sock)
{
    static atomic_int injected;
    SRT_SOCKSTATUS (*real_getsockstate)(SRTSOCKET) =
        dlsym(RTLD_NEXT, "srt_getsockstate");
    SRT_SOCKSTATUS state = real_getsockstate(sock);

    if (state == SRTS_CONNECTED && srt_getrejectreason(sock) == SRT_REJ_UNKNOWN
        && !atomic_exchange(&injected, 1))
    {
        static const char marker[] = "srt status fixture: injected BROKEN/UNKNOWN\n";
        (void) write(STDERR_FILENO, marker, sizeof(marker) - 1);
        return SRTS_BROKEN;
    }
    return state;
}
