#include "audio_host.h"
#include <dolphin/ar.h>
#include <dolphin/os.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>

typedef struct Transfer {
    struct Transfer* next;
    ARQRequest* request;
    uintptr_t owner;
    u32 type, priority, length;
    uintptr_t source, dest;
    ARQCallback callback;
} Transfer;
static Transfer* head;
static Transfer* tail;
static pthread_mutex_t mutex = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t ready = PTHREAD_COND_INITIALIZER;
static pthread_once_t once = PTHREAD_ONCE_INIT;
static u32 chunk_size = 4096;
static void* worker(void* unused) {
    (void)unused;
    for (;;) {
        pthread_mutex_lock(&mutex);
        while (!head) pthread_cond_wait(&ready, &mutex);
        pthread_mutex_unlock(&mutex);
        // A DMA completion is an interrupt: it cannot reenter game code until
        // the caller has finished its critical section and restored interrupts.
        int enabled = OSDisableInterrupts();
        pthread_mutex_lock(&mutex);
        Transfer* transfer = head;
        if (transfer) { head = transfer->next; if (!head) tail = NULL; }
        pthread_mutex_unlock(&mutex);
        if (transfer) {
            unsigned size;
            u8* aram = MeleeNativeARAM(&size);
            uintptr_t offset = transfer->type == 0 ? transfer->dest : transfer->source;
            void* memory = (void*)(transfer->type == 0 ? transfer->source : transfer->dest);
            if (!aram || !memory || offset > size || transfer->length > size - offset)
                OSPanic(__FILE__, __LINE__, "ARQ transfer outside ARAM or null host buffer");
            if (transfer->type == 0) memcpy(aram + offset, memory, transfer->length);
            else memcpy(memory, aram + offset, transfer->length);
            if (transfer->callback) transfer->callback(transfer->request);
            free(transfer);
        }
        OSRestoreInterrupts(enabled);
    }
    return NULL;
}
static void start_worker(void) {
    pthread_t thread;
    if (pthread_create(&thread, NULL, worker, NULL)) OSPanic(__FILE__, __LINE__, "Cannot create ARQ worker");
    pthread_detach(thread);
}
void ARQInit(void) { pthread_once(&once, start_worker); }
/* Deterministic mode (MeleeNativeDeterministicIO): the copy happens now on the game thread and the
 * callback fires at the next VI pump, so ARAM loads finish on the same frame on every device. */
int MeleeNativeDeterministicIO(void);
static Transfer* deferred_head;
static Transfer* deferred_tail;
static void copy_now(Transfer* transfer) {
    unsigned size;
    u8* aram = MeleeNativeARAM(&size);
    uintptr_t offset = transfer->type == 0 ? transfer->dest : transfer->source;
    void* memory = (void*)(transfer->type == 0 ? transfer->source : transfer->dest);
    if (!aram || !memory || offset > size || transfer->length > size - offset)
        OSPanic(__FILE__, __LINE__, "ARQ transfer outside ARAM or null host buffer");
    if (transfer->type == 0) memcpy(aram + offset, memory, transfer->length);
    else memcpy(memory, aram + offset, transfer->length);
}
int MeleeNativeArqDeferredPending(void) { return deferred_head != NULL; }
/* Rollback: completions queued by frames a restore undid must not reach the restored state. */
unsigned MeleeNativeArqDiscardDeferred(void) {
    unsigned n = 0;
    int enabled = OSDisableInterrupts();
    Transfer* t = deferred_head;
    deferred_head = deferred_tail = NULL;
    OSRestoreInterrupts(enabled);
    while (t) { Transfer* next = t->next; free(t); t = next; ++n; }
    return n;
}
void MeleeNativePumpArq(void) {
    if (!deferred_head) return;
    int enabled = OSDisableInterrupts();
    Transfer* ready = deferred_head;
    deferred_head = deferred_tail = NULL;
    while (ready) {
        Transfer* next = ready->next;
        if (ready->callback) ready->callback(ready->request);
        free(ready);
        ready = next;
    }
    OSRestoreInterrupts(enabled);
}
void ARQPostRequest(ARQRequest* request, uintptr_t owner, u32 type, u32 priority,
                    uintptr_t source, uintptr_t dest, u32 length, ARQCallback callback) {
    if (!request || type > 1 || priority > 1) OSPanic(__FILE__, __LINE__, "Invalid ARQ request");
    if (MeleeNativeDeterministicIO()) {
        Transfer* transfer = malloc(sizeof(*transfer));
        if (!transfer) OSPanic(__FILE__, __LINE__, "Cannot allocate ARQ request");
        *transfer = (Transfer){NULL, request, owner, type, priority, length, source, dest, callback};
        copy_now(transfer);
        int enabled = OSDisableInterrupts();
        if (deferred_tail) deferred_tail->next = transfer; else deferred_head = transfer;
        deferred_tail = transfer;
        OSRestoreInterrupts(enabled);
        return;
    }
    ARQInit();
    Transfer* transfer = malloc(sizeof(*transfer));
    if (!transfer) OSPanic(__FILE__, __LINE__, "Cannot allocate ARQ request");
    *transfer = (Transfer){NULL, request, owner, type, priority, length, source, dest, callback};
    pthread_mutex_lock(&mutex);
    // Preserve ordering within a priority, especially paired relay-buffer copies.
    if (priority && head && !head->priority) { transfer->next = head; head = transfer; }
    else if (priority && head) {
        Transfer* cursor = head;
        while (cursor->next && cursor->next->priority) cursor = cursor->next;
        transfer->next = cursor->next; cursor->next = transfer;
        if (!transfer->next) tail = transfer;
    } else { if (tail) tail->next = transfer; else head = transfer; tail = transfer; }
    pthread_cond_signal(&ready);
    pthread_mutex_unlock(&mutex);
}
static void remove_matching(ARQRequest* request, uintptr_t owner, int mode) {
    int enabled = OSDisableInterrupts();
    pthread_mutex_lock(&mutex);
    Transfer** link = &head; tail = NULL;
    while (*link) {
        Transfer* t = *link;
        if (mode == 2 || (mode == 0 ? t->request == request : t->owner == owner)) { *link = t->next; free(t); }
        else { tail = t; link = &t->next; }
    }
    pthread_mutex_unlock(&mutex);
    // Deferred completions of a removed request must not fire either.
    link = &deferred_head; deferred_tail = NULL;
    while (*link) {
        Transfer* t = *link;
        if (mode == 2 || (mode == 0 ? t->request == request : t->owner == owner)) { *link = t->next; free(t); }
        else { deferred_tail = t; link = &t->next; }
    }
    OSRestoreInterrupts(enabled);
}
void ARQRemoveRequest(ARQRequest* request) { remove_matching(request, 0, 0); }
void ARQRemoveOwnerRequest(uintptr_t owner) { remove_matching(NULL, owner, 1); }
void ARQFlushQueue(void) { remove_matching(NULL, 0, 2); }
void ARQReset(void) { ARQFlushQueue(); }
void ARQSetChunkSize(u32 size) { if (!size || (size & 31)) OSPanic(__FILE__, __LINE__, "Invalid ARQ chunk size"); chunk_size = size; }
u32 ARQGetChunkSize(void) { return chunk_size; }
