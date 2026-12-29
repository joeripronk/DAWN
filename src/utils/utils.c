#include <string.h>
#include <ctype.h>
#include <errno.h>
#include <limits.h>

#include <stdarg.h>
#include <syslog.h>
#include <stdio.h>
#include <inttypes.h>

#include "utils.h"

// Size implied by https://man7.org/linux/man-pages/man3/strerror.3.html
// Thread-local: dawnlog_perror() may be called from the uloop and UDP threads.
__thread char dawnlog_pbuf[1024] = "NOT SET";

static int _logdest = DAWNLOG_DEST_SYSLOG; // Assume daemon, logging to syslog
static int _logmin = DAWNLOG_ALWAYS;      // Anything of lower priority is suppressed

void dawnlog_dest(int logdest)
{
    _logdest = logdest;
}

void dawnlog_minlevel(int level)
{
    // Don't allow certain prioriites to be suppressed
    if (level < DAWNLOG_ALWAYS)
    {
        _logmin = level;
    }
}

int dawnlog_showing(int level)
{
    // Mask off flag bits (eg DAWNLOG_PERROR) the same way dawnlog() does,
    // so the guard and the message agree on the priority
    return((level & DAWNLOG_PRIMASK) >= _logmin);
}

void dawnlog(int level, const char* fmt, ...)
{

    if ((level & DAWNLOG_PRIMASK) >= _logmin)
    {
        // Attempt to replicate what perror() does...
        // dawnlog_buf is already referenced by macro expanded format string, so set it to a value
        if ((level & DAWNLOG_PERROR) == DAWNLOG_PERROR)
        {
#if defined(__GLIBC__) && defined(_GNU_SOURCE)
            // GNU strerror_r() may return a static string instead of filling
            // the buffer (e.g. for an unknown errno).
            const char *errstr = strerror_r(errno, dawnlog_pbuf, sizeof(dawnlog_pbuf));
            if (errstr != dawnlog_pbuf)
                snprintf(dawnlog_pbuf, sizeof(dawnlog_pbuf), "%s", errstr);
#else
            if (strerror_r(errno, dawnlog_pbuf, sizeof(dawnlog_pbuf)) != 0)
                snprintf(dawnlog_pbuf, sizeof(dawnlog_pbuf), "Unknown error %d", errno);
#endif
        }

        va_list ap;
        va_start(ap, fmt);

        int sl = LOG_NOTICE;  // Should always be mapped to a different value
        char *iotag = "default: ";

        // The level carries flag bits (eg DAWNLOG_PERROR) which the cases do not
        switch (level & DAWNLOG_PRIMASK)
        {
        case DAWNLOG_ERROR:
            sl = LOG_ERR;
            iotag = "error: ";
            break;
        case DAWNLOG_WARNING:
            sl = LOG_WARNING;
            iotag = "warning: ";
            break;
        case DAWNLOG_ALWAYS:
            sl = LOG_INFO;
            iotag = "info: ";
            break;
        case DAWNLOG_INFO:
            sl = LOG_INFO;
            iotag = "info: ";
            break;
        case DAWNLOG_TRACE:
            sl = LOG_DEBUG;
            iotag = "trace: ";
            break;
        case DAWNLOG_DEBUG:
            sl = LOG_DEBUG;
            iotag = "debug: ";
            break;
        }

        if (_logdest == DAWNLOG_DEST_SYSLOG)
        {
            vsyslog(sl, fmt, ap);
        }
        else
        {
            int l = strlen(fmt);
            if (l)
            {
                int prio = level & DAWNLOG_PRIMASK;
                FILE* f = (prio == DAWNLOG_ERROR || prio == DAWNLOG_WARNING) ? stderr : stdout;

                fprintf(f, "%s", iotag);
                vfprintf(f, fmt, ap);

                // Messages created for syslog() may not have a closing newline, so add one if using stdio
                if (fmt[l - 1] != '\n')
                    fprintf(f, "\n");
            }
        }

        va_end(ap);
    }
}

/* Return pointer to filename part of full path */
const char* dawnlog_basename(const char* file)
{
    char* xfile = strrchr(file, '/');

    return(xfile ? xfile + 1 : file);
}

long dawn_timer_period_ms(long long seconds)
{
    long long period_ms = seconds * 1000;

    // A zero or negative period would arm an immediate repeating timer and
    // starve the uloop; the INT_MAX cap avoids signed overflow.
    if (period_ms < 1000)
        period_ms = 1000;
    if (period_ms > INT_MAX)
        period_ms = INT_MAX;

    return (long)period_ms;
}


#ifdef DAWN_MUTEX_WRAP
// Log that a mutex managed resource is being accessed so that messages can be scrutinised for bugs
void _dawn_mutex_require(pthread_mutex_t* m, char* f, int l)
{
    // Rely on compile time hack that we can see pthread_t is unsigned long on this dev platform
    if (sizeof(pthread_t) == sizeof(unsigned long))
    {
        pthread_t moi = pthread_self();

        // Do not probe with trylock()/unlock(): if the mutex is unlocked,
        // another thread could acquire it between the two calls and have its
        // lock released by this diagnostic.
        dawnlog_debug("MUTEX require = %" PRIXPTR "@%s:%d[%lu]", m, dawnlog_basename(f), l, (unsigned long)moi);
    }

    return;
}

// Log that a mutex managed resource is being locked so that messages can be scrutinised for bugs
int _dawn_mutex_lock(pthread_mutex_t* m, char* f, int l)
{
    // Rely on compile time hack that we can see pthread_t is unsigned long on this dev platform
    if (sizeof(pthread_t) == sizeof(unsigned long))
    {
        pthread_t moi = pthread_self();

        dawnlog_debug("MUTEX    lock = %" PRIXPTR "@%s:%d[%lu]", m, dawnlog_basename(f), l, (unsigned long)moi);
    }
    else
        dawnlog_debug("MUTEX    lock = %" PRIXPTR "@%s:%d", m, dawnlog_basename(f), l);

    return pthread_mutex_lock(m);
}

// Log that a mutex managed resource is being unlocked so that messages can be scrutinised for bugs
int _dawn_mutex_unlock(pthread_mutex_t* m, char* f, int l)
{
    // Rely on compile time hack that we can see pthread_t is unsigned long on this dev platform
    if (sizeof(pthread_t) == sizeof(unsigned long))
    {
        pthread_t moi = pthread_self();

        dawnlog_debug("MUTEX  unlock = %" PRIXPTR "@%s:%d[%lu]", m, dawnlog_basename(f), l, (unsigned long)moi);
    }
    else
        dawnlog_debug("MUTEX  unlock = %" PRIXPTR "@%s:%d", m, dawnlog_basename(f), l);

    return pthread_mutex_unlock(m);
}
#endif
