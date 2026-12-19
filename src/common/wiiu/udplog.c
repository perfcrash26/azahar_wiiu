// Mirrors every OSReport line to UDP broadcast port 4405 (what udplogserver and
// WHBLogUdp use), so logs are visible on real hardware without a logging plugin,
// and, with UDPLOG_SD, appends it to log.txt in the app's SD folder, which still
// has the lines from before the network is up or after it goes down.
// Link with -Wl,--wrap=OSReport (udplog_enable() in CMakeLists.txt) and call
// udplog_init() early in main(). Collect with tools/udplisten.py (or udplogserver).

#ifdef __WIIU__ // the Wii U build only (common is also built for the reference runner and the PC)

#include "common/wiiu/udplog.h"

#include <coreinit/spinlock.h>
#include <coreinit/thread.h>
#include <coreinit/time.h>

#include <arpa/inet.h>
#include <netinet/in.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#include "common/wiiu/home.h"

#define UDPLOG_PORT 4405
// every line starts with this, so logs from different apps sharing the
// listener (out/hw/udplog.txt) can be told apart
#ifndef UDPLOG_TAG
#define UDPLOG_TAG "azahar"
#endif

void __real_OSReport(const char *fmt, ...);

static volatile int sSocket = -1;

// SD card copy. Logging threads only append to a ring buffer in memory; one
// writer thread opens the file (that took ~6 s on the console) and writes the
// ring out twice a second, so no logging thread ever waits on the file system.
// When the ring is full, lines are dropped and counted, never waited for.
#ifndef UDPLOG_SD
#define UDPLOG_SD 1
#endif
#if UDPLOG_SD
#define RING_SIZE (256 * 1024)
static char sRing[RING_SIZE];
static uint32_t sHead, sTail; // free-running; under sRingLock
static uint32_t sDropped;
static OSSpinLock sRingLock;
static volatile int sWriterRun, sWriterDone;
static OSThread sWriterThread;
static uint8_t sWriterStack[32 * 1024] __attribute__((aligned(16)));

static void
ring_put(const char *buf, uint32_t n)
{
   if (!sWriterRun) {
      return; // no SD writer (release builds, or after the writer stopped)
   }
   OSUninterruptibleSpinLock_Acquire(&sRingLock);
   if (sHead - sTail + n > RING_SIZE) {
      sDropped++;
   } else {
      for (uint32_t i = 0; i < n; i++) {
         sRing[(sHead + i) % RING_SIZE] = buf[i];
      }
      sHead += n;
   }
   OSUninterruptibleSpinLock_Release(&sRingLock);
}

// Move what's in the ring to f; returns bytes written.
static uint32_t
ring_drain(FILE *f)
{
   static char out[16384];
   uint32_t total = 0;
   for (;;) {
      OSUninterruptibleSpinLock_Acquire(&sRingLock);
      uint32_t n = sHead - sTail;
      if (n > sizeof(out)) {
         n = sizeof(out);
      }
      for (uint32_t i = 0; i < n; i++) {
         out[i] = sRing[(sTail + i) % RING_SIZE];
      }
      sTail += n;
      uint32_t dropped = sDropped;
      sDropped = 0;
      OSUninterruptibleSpinLock_Release(&sRingLock);
      if (dropped) {
         fprintf(f, "udplog: %u lines dropped (ring full)\n", dropped);
      }
      if (!n) {
         return total;
      }
      fwrite(out, 1, n, f);
      total += n;
   }
}

static int
writer_main(int argc, const char **argv)
{
   char path[96];
   snprintf(path, sizeof(path), "%slog.txt", WiiUHomeDir());
   FILE *f = fopen(path, "a"); // fails harmlessly where there's no SD card
   if (f) {
      fputs("---- new session ----\n", f);
   }
   while (f && sWriterRun) {
      if (ring_drain(f)) {
         // fflush alone leaves the new data out of the FAT directory entry until fclose, so a
         // power-off (after a freeze) lost the whole session; fsync commits it
         fflush(f);
         fsync(fileno(f));
      }
      OSSleepTicks(OSMillisecondsToTicks(500));
   }
   if (f) {
      ring_drain(f);
      fclose(f);
   }
   sWriterDone = 1;
   return 0;
}

static void
writer_start(void)
{
   OSInitSpinLock(&sRingLock);
   sWriterRun = 1;
   OSCreateThread(&sWriterThread, writer_main, 0, NULL, sWriterStack + sizeof(sWriterStack), sizeof(sWriterStack),
                  20, OS_THREAD_ATTRIB_AFFINITY_ANY | OS_THREAD_ATTRIB_DETACHED);
   OSSetThreadName(&sWriterThread, "udplog sd writer");
   OSResumeThread(&sWriterThread);
}

// Last lines out at exit, but never hold the exit up for more than a second.
static void
writer_stop(void)
{
   if (!sWriterRun) {
      return; // never started (release builds)
   }
   sWriterRun = 0;
   for (int i = 0; i < 100 && !sWriterDone; i++) {
      OSSleepTicks(OSMillisecondsToTicks(10));
   }
}
#else
static void ring_put(const char *buf, uint32_t n) {}
static void writer_start(void) {}
static void writer_stop(void) {}
#endif

static OSTime sEpoch; // UDP lines get "[+seconds since udplog_init]"
static struct sockaddr_in sAddr;

// At exit, stop sending before wut tears the socket library down: threads that
// log during shutdown (emulation threads still shutting down)
// would otherwise sendto() on a dead socket stack, which can hang the exit to
// the Wii U Menu.
static void
udplog_shutdown(void)
{
   int s = sSocket;
   sSocket = -1;
   if (s >= 0) {
      close(s);
   }
   writer_stop();
}

void
udplog_stop(void)
{
   udplog_shutdown();
}

void
udplog_init(void)
{
   if (sSocket >= 0) {
      return;
   }
   sEpoch = OSGetSystemTime();
   atexit(udplog_shutdown);
#ifndef CITRA_WIIU_RELEASE
   // release builds (Exp#): no logging - no SD log.txt, no UDP socket
   writer_start();
   udplog_open_socket();
#endif
}

// The UDP broadcast socket (dev builds only: from udplog_init)
void
udplog_open_socket(void)
{
   if (sSocket >= 0) {
      return;
   }
   int s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
   if (s < 0) {
      return;
   }
   int on = 1;
   setsockopt(s, SOL_SOCKET, SO_BROADCAST, &on, sizeof(on));
   sAddr.sin_family = AF_INET;
   sAddr.sin_port = htons(UDPLOG_PORT);
   sAddr.sin_addr.s_addr = htonl(INADDR_BROADCAST);
   sSocket = s;
}

// One line straight to the socket and the SD ring, without OSReport or the log backend (the
// watchdog: works while another thread holds those locks)
void
udplog_raw(const char *line, int len)
{
   char buf[256];
   uint64_t ms = OSTicksToMilliseconds(OSGetSystemTime() - sEpoch);
   int n = snprintf(buf, sizeof(buf), "[" UDPLOG_TAG " +%llu.%03llu] %.*s\n", ms / 1000, ms % 1000, len, line);
   if (n <= 0) {
      return;
   }
   if (n >= (int)sizeof(buf)) {
      n = sizeof(buf) - 1;
   }
   if (sSocket >= 0) {
      sendto(sSocket, buf, n, 0, (struct sockaddr *)&sAddr, sizeof(sAddr));
   }
   ring_put(buf, n);
}

void
__wrap_OSReport(const char *fmt, ...)
{
   char buf[1024];
   uint64_t ms = sSocket >= 0 ? OSTicksToMilliseconds(OSGetSystemTime() - sEpoch) : 0;
   int prefix = snprintf(buf, sizeof(buf), "[" UDPLOG_TAG " +%llu.%03llu] ", ms / 1000, ms % 1000);
   va_list ap;
   va_start(ap, fmt);
   int n = vsnprintf(buf + prefix, sizeof(buf) - prefix, fmt, ap);
   va_end(ap);
   if (n < 0) {
      return;
   }
   n += prefix;
   if (n >= (int)sizeof(buf)) {
      n = sizeof(buf) - 1;
   }
   __real_OSReport("%s", buf + prefix); // the Cemu log has its own timestamps
   if (sSocket >= 0) {
      sendto(sSocket, buf, n, 0, (struct sockaddr *)&sAddr, sizeof(sAddr));
   }
   ring_put(buf, n);
}

#endif // __WIIU__
