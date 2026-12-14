#include "os_runtime.h"
#include <dolphin/os.h>
#include <stdio.h>
#include <stdlib.h>
#include <fenv.h>
#include <unistd.h>
#define CHECK(x) do { if (!(x)) { fprintf(stderr,"%s:%d: %s\n",__FILE__,__LINE__,#x); abort(); } } while(0)
static OSTime now;
OSTime OSGetTime(void) { return now; }
u32 OSGetPhysicalMemSize(void) { return 24 * 1024 * 1024; }
static int count, order[16];
static OSAlarm once, periodic, cancel_me;
static void cancelled(OSAlarm* alarm, OSContext* context) { (void)alarm; (void)context; abort(); }
static void fired(OSAlarm* alarm, OSContext* context) {
    CHECK(context == OSGetCurrentContext());
    order[count++] = alarm == &once ? 1 : 2;
    if (alarm == &once) OSCancelAlarm(&cancel_me);
    if (count == 3) OSCancelAlarm(&periodic);
}
static int ticks;
static void tick(OSAlarm* alarm, OSContext* context) { (void)alarm; (void)context; ticks++; }
extern int OSJoinThread(OSThread*, void**);
static void* worker(void* argument) {
    CHECK(OSGetCurrentThread() != NULL);
    MeleeNativeReportThreadInfo();
    int enabled = OSDisableInterrupts();
    CHECK(enabled == 1);
    OSRestoreInterrupts(enabled);
    return argument;
}
int main(void) {
    MeleeNativeReportThreadInfo();
    CHECK(OSSecondsToTicks(1) == 40500000);
    int outer = OSDisableInterrupts(); CHECK(outer == 1);
    int inner = OSDisableInterrupts(); CHECK(inner == 0);
    CHECK(OSRestoreInterrupts(inner) == 0);
    CHECK(OSRestoreInterrupts(outer) == 0);
    OSInitAlarm(); OSCreateAlarm(&once); OSCreateAlarm(&periodic); OSCreateAlarm(&cancel_me);
    OSSetAlarm(&once, 10, fired); OSSetAlarm(&cancel_me, 12, cancelled);
    OSSetPeriodicAlarm(&periodic, 5, 10, fired);
    now=4; MeleeNativePumpAlarms(); CHECK(count==0);
    now=5; MeleeNativePumpAlarms(); CHECK(count==1 && order[0]==2);
    now=20; MeleeNativePumpAlarms(); CHECK(count==3 && order[1]==1 && order[2]==2);
    now=100; MeleeNativePumpAlarms(); CHECK(count==3);
    // A late pump delivers every elapsed period; a long stall replays at most four.
    static OSAlarm ticker; OSCreateAlarm(&ticker); OSSetPeriodicAlarm(&ticker, 100, 10, tick);
    MeleeNativePumpAlarms(); CHECK(ticks==1);
    now=130; MeleeNativePumpAlarms(); CHECK(ticks==4);
    now=1000; MeleeNativePumpAlarms(); CHECK(ticks==8);
    OSCancelAlarm(&ticker);
    // Pad-poll phase lock: a 1/60 s alarm in phase with jittery retrace wakes gives 0 or 2 polls per wake
    // without the lock; with it, after the first move, exactly one per wake.
    {
        const OSTime P = OSSecondsToTicks(1.0F / 60), jitter_max = P / 10;  /* +-1.7 ms wake jitter */
        const long long Pns = 16666667;
        int bad_unlocked = 0, bad_locked = 0;
        for (int locked = 0; locked < 2; ++locked) {
            static OSAlarm pad; ticks = 0; OSCreateAlarm(&pad);
            now = 1000 * P; OSSetPeriodicAlarm(&pad, now + P, P, tick);  /* fires exactly on the wakes */
            unsigned seed = 12345;
            for (int k = 1; k <= 3000; ++k) {
                seed = seed * 1103515245u + 12345u;
                OSTime j = (OSTime) ((seed >> 8) % (unsigned) (2 * jitter_max + 1)) - jitter_max;
                now = 1000 * P + k * P + j;
                int before = ticks; MeleeNativePumpAlarms();
                if (locked) MeleeNativeLockPollPhase(Pns - (long long) ((double) j * 1e9 / OS_TIMER_CLOCK));
                int got = ticks - before;
                if (k > 2 && got != 1) { if (locked) ++bad_locked; else ++bad_unlocked; }
            }
            OSCancelAlarm(&pad);
        }
        CHECK(bad_unlocked > 100 && bad_locked == 0);
        // Non-60 Hz periodic alarms are never moved.
        static OSAlarm slow; OSCreateAlarm(&slow); now = 5000 * P;
        OSSetPeriodicAlarm(&slow, now + 10, P * 2, tick);
        CHECK(MeleeNativeLockPollPhase(10) == 0);
        OSCancelAlarm(&slow);
    }
    OSThread thread;
    int marker = 42;
    CHECK(OSCreateThread(&thread, worker, &marker, NULL, 0, 16, 0));
    CHECK(OSCheckActiveThreads() == 1 && thread.suspend == 1);
    CHECK(OSResumeThread(&thread) == 1);
    void* result = NULL;
    CHECK(OSJoinThread(&thread, &result) && result == &marker);
    CHECK(OSCheckActiveThreads() == 0);
    OSContext context; OSClearContext(&context); OSSetCurrentContext(&context);
    fesetround(FE_DOWNWARD); OSSaveFPUContext(&context); CHECK((context.fpscr & 3)==3);
    context.fpscr=0; OSLoadFPUContext(&context); CHECK(fegetround()==FE_TONEAREST);
    OSClearContext(&context); CHECK(OSGetCurrentContext()!=&context);
    char directory[]="/tmp/melee-os-test-XXXXXX"; CHECK(mkdtemp(directory));
    MeleeNativeConfigureOS(directory, NULL); OSSetSoundMode(0); OSSetProgressiveMode(1);
    MeleeNativeConfigureOS(directory, NULL); CHECK(OSGetSoundMode()==0 && OSGetProgressiveMode()==1);
    char path[256]; snprintf(path,sizeof(path),"%s/console-settings.txt",directory); unlink(path); rmdir(directory);
    puts("PASS: nested interrupts, alarm ordering/cancellation, pad-poll phase lock, native clock constants, FPU rounding, settings IO");
}
