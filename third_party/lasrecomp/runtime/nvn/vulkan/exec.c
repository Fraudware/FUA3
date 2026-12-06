// Executes recorded NVN command lists with Vulkan (port of renderer.m; same structure, same behaviour).
#include <SDL3/SDL_cpuinfo.h>
#include <SDL3/SDL_timer.h>
#include <float.h>
#include <math.h>
#include <stdarg.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <sys/stat.h>
#ifdef __linux__
#include <errno.h>
#include <sys/mman.h>
#include <unistd.h>
#endif

#include "../../kernel.h"
#include "shaders.h"
#include "vk.h"
#include "record.h"
#include "../renderer.h"
#include "../pace.h"
#include "../recolour.h"
#include "../screen_filter.h"
#include "../shader_prep.h"
#include "../../settings.h"

static uint64_t stat_draws, stat_skipped, stat_passes, stat_dispatches, stat_wait_ns, stat_flushes, stat_feedback_copies;
// (gfast resident) dispatches run resident, ranges reused / copied in, flushes by cause (another command, partial
// overlap, scratch full, heap fallback), KB copied in / back
// (keep) kept ranges used by a run, KB the CPU's writes brought into them, draws reading one, kept ranges made / dropped
enum { GRS_DISP, GRS_REUSE, GRS_NEW, GRS_FL_CMD, GRS_FL_OVERLAP, GRS_FL_FULL, GRS_FL_HEAP, GRS_IN, GRS_BACK,
       GRS_KEEP_HIT, GRS_KEEP_IN, GRS_KEEP_DRAW, GRS_KEEP_NEW, GRS_KEEP_DROP, GRS_KEEP_SKIP, GRS_KEEP_WARN, GRS_N };
static uint64_t stat_gres[GRS_N];
// (the guest heap for shaders in chunks: with the heap import below)
static uint32_t gc_shift;
static uint32_t gmem_chunk_shift(void);
static VkDescriptorSetLayout gmem_chunk_layout(void);
static void gc_scan_pointers(const uint32_t *w, uint64_t bytes);
static bool gc_lazy;
static int gc_imported;
static uint64_t gc_imported_bytes, stat_gc_misses;
static uint64_t gmem_heap_size(void);
static void gc_frame(void);
static uint64_t stat_upload_bytes;
static uint64_t prof_cb_reused, prof_cb_copied;  // (VK_PROF) lean constant blocks: copies reused, made (cbuf_lean)
static bool cbuf_lean(void);
static uint64_t prof_prog_memo, prof_pipe_memo, prof_key_draws;  // (VK_PROF) key memo answers (get_program), draws
static bool key_memo_on(void);
static uint64_t prof_sets_reused, prof_sets_new;  // (VK_PROF) set reuse (allocations: record.c RecStats)
static bool set_reuse_on(void);
static uint64_t prof_slot_wait;  // (VK_PROF) sub(): ring slot waits (ns; GPU waits, inside "pre" when begin_pass starts a submission)
static uint64_t prof_hook_draws, prof_hook_known;  // (VK_PROF) draws through the texture hook pass, with a known texture
// LARECOMP_VK_PROF=1: render-thread time per category in the fps log (exec = whole command lists, draw = draw(),
// sets = descriptor sets incl. cbuf copies, vtx = index scan + vertex copies, submit = vkQueueSubmit2)
static int prof = -1;
static uint64_t stat_clear_folded;  // (clear fold: clears made a pass's load op)
static uint64_t prof_disp, prof_disp_prog, prof_disp_snap, prof_disp_gf, prof_disp_set, prof_pass;  // (VK_PROF) dispatch CPU time and parts; begin_pass
static uint64_t stat_cs_overlap, stat_cs_barrier;  // (compute overlap: dispatches without / with a barrier before them)
static uint64_t prof_sets_cb, prof_sets_tx, prof_sets_al, prof_sets_up;  // (VK_PROF) stage_set's parts: constant buffers, textures, allocate, write
static uint64_t prof_exec, prof_draw, prof_sets, prof_vtx, prof_submit, prof_pre, prof_key, prof_dyn, prof_tex, prof_up, prof_gpu;
static VkQueryPool prof_qp;  // the GPU timer's timestamps (3 per ring slot: start, end, window image acquired)
static uint64_t prof_win, prof_span, prof_wframes;  // (profiling) the window image's submissions: GPU ns, frame spans, count
// (profiling) GPU time not in a span: from a frame's window submission end to the next frame's first game submission
// (its uploads, then idle), the idle before game submissions inside a frame, and the upload buffers' own time
static uint64_t prof_between, prof_idle, prof_upl, prof_upl_n, gpu_win_end;
static uint64_t cum_exec, cum_wait, cum_draws, cum_submits;  // (profiling) never reset: hitch log
static uint32_t prof_end_line[4096];  // passes ended, by the exec.c line that ended them (0: submit / present)
uint64_t prof_views_created;  // textures.c vk_image_view cache misses
uint64_t prof_up_ns = ~0ull;  // textures.c upload checks (~0: profiling off)
#define PROF_T0() uint64_t prof_t0_ = prof ? SDL_GetTicksNS() : 0
#define PROF_ADD(v) do { if (prof) v += SDL_GetTicksNS() - prof_t0_; } while (0)
static _Atomic int stat_compiles;
static uint64_t op_counts[CMD_COUNT];
bool g_debug_frame;
static char stats_text[2048];
void vk_collect_dead(void);

// ================================================================== submissions
// A submission = optional upload command buffer + the main one, signalling the timeline with its number.
// Every call on a command buffer, the descriptor pools and the queue goes through record.c (the recorder thread, or
// at once with it off): this file decides, the recorder calls. submit_seq counts what this thread handed to the
// recorder (what it will have submitted, in this order); rec_submitted() is what the driver has.
#define SUBS VK_SUBS
typedef struct {
    VkCommandBuffer main, upload;       // (allocated once, vk_exec_init: the pool is the recorder's from then on)
    bool main_begun, upload_begun, ts;  // ts: GPU timestamps written (the GPU timer)
    VkPipeline compute_pipeline;
    VkDescriptorSet compute_set;
    bool ts_skip;                       // (waits on the window image: not counted, see vk_gpu_total_ns)
    bool ts_win;                        // the window image's submission: a 3rd timestamp after its acquire wait
    bool ts_up;                         // (profiling) its upload buffer's start / end timestamps (4th, 5th)
    uint64_t seq;
    // (its descriptor pools: record.c, per slot)
} Sub;
static Sub subs[SUBS];
static int cur_sub;
static void ss_forget(void);
static uint64_t submit_seq;  // last handed to the recorder (= submitted, with the recorder off)
static pthread_mutex_t seq_lock = PTHREAD_MUTEX_INITIALIZER;
static bool in_pass;
static int passes_in_sub;  // render passes in the submission being recorded (LARECOMP_CHUNK_PASSES, begin_pass)
// (resolve_feedback) the depth attachment that may be sampled in place with no barrier: none after a draw or clear wrote
// depth / stencil or a pass ended (copies, dispatches); set again after the pass break and barrier that order the
// writes before the reads
static NvnTexture *depth_read_safe;
static uint64_t stat_depth_inplace, stat_depth_inplace_breaks;  // (stats) depth sampled in place; pass breaks for it

// CPU / GPU overlap (as renderer.m: the Metal backend, metal-overlap). The game's frame loop submits a frame, presents
// it, and at once waits on that frame's fence (every SyncWait is on the newest submission), so it builds frame N+1
// only once the GPU has finished frame N: a frame costs CPU + GPU time in series. Here the wait is taken one fence
// late: SyncWait(fence N) waits for fence N-1's submission and returns, and the next SyncWait waits for N. The CPU
// builds frame N+1 while the GPU draws N; at most two frames of GPU work are queued; a fence already complete is never
// waited for. Everything this backend recycles is keyed on the timeline (sub(), vk_transient, the set pools after the
// slot's wait, readbacks and screenshots wait on their own submission), not on the game's fence, so only the game
// thread's wait changes. What the game may touch in that frame while the GPU still reads it: its per-frame vertex /
// index data in the guest heap (bound in place; an engine built to overlap double-buffers it anyway), uniform data is
// copied at translation (guest_copy), GPU results the CPU reads (texture / buffer copies) are flushed synchronously,
// and the storage buffers it rewrites one frame ahead get copies (snap_storage). The timing counters are read a frame
// before their GPU time is known: in this mode an end counter reports the latest completed frame's GPU span
// (cq_resolve keeps it host side and no longer writes the game's memory late - the game may have reused the slot).
// LARECOMP_GPU_OVERLAP=0: off (the wait on the fence's own submission, as before); =1: on.
#define VK_OVERLAP_DEFAULT 1  // on where the write watch can run (overlap_on: off by itself without page write tracking)
static uint64_t deferred_seq;   // (seq_lock) the fence the game was told is done but whose submission wasn't waited for
static uint64_t stat_deferred;  // SyncWaits returned without waiting (stats)
static uint64_t stat_snap_bytes, stat_snap_copies;  // storage copies made (snap_storage; stats, per period)
// The overlap needs the storage write watch (snap_storage: the OS's page write tracking), the only thing that catches
// the game rewriting its light lists with the same bytes while the GPU reads them. Where the OS gives no tracking
// (Linux over a userptr or dma-buf heap - AMD, the Steam Deck -, a kernel before 6.7 without PAGEMAP_SCAN, a
// container without userfaultfd, a Windows window reserved without write watch) the overlap turns itself off: the
// full fence wait as before. LARECOMP_GPU_OVERLAP=1 forces it on anyway (tests; the hash probe stands in for the
// watch then), =0 turns it off.
static int pages_cpu_written(uint64_t addr, uint64_t size, uint32_t since, uint32_t *now);  // (the page tables below)
static const char *heap_tracking_reason(void);  // (why the heap has no page write tracking, for the log)
static bool overlap_on(void) {
    static int on = -1;
    if (on < 0) {
        const char *e = getenv("LARECOMP_GPU_OVERLAP"), *w = getenv("LARECOMP_OVERLAP_WATCH");
        uint32_t g;
        bool tracked = (!w || atoi(w) != 0) && pages_cpu_written(HEAP_BASE, 4096, 0, &g) >= 0;
        if (e) on = atoi(e) != 0;
        else if (VK_OVERLAP_DEFAULT && !tracked) {
            on = 0;
            LOG("[vk] GPU overlap off: no page write tracking on this system (%s); LARECOMP_GPU_OVERLAP=1 forces it on\n",
                w && atoi(w) == 0 ? "LARECOMP_OVERLAP_WATCH=0" : heap_tracking_reason());
            return on;
        } else on = VK_OVERLAP_DEFAULT;
        LOG("[vk] GPU overlap %s (the game's frame fence waited one frame late; LARECOMP_GPU_OVERLAP=%d: %s%s)\n", on ? "on" : "off",
            !on, on ? "off" : "on", on && !tracked ? "; forced without page write tracking: the hash probe instead of the write watch" : "");
    }
    return on;
}
static _Atomic uint64_t g_last_gpu_frame_ticks;  // (overlap) the latest resolved counter pair's GPU span, in Switch GPU ticks
static const uint64_t *cq_last_out;              // (cq_lock) the counter resolved last and its GPU ticks: a pair may straddle
static uint64_t cq_last_ticks;                   // two submissions
static uint64_t snap_ring_end(void);             // (snap_storage: the copies' ring after the game's heap, for gmem_heap_size)

// Lower bound from successful Vulkan waits and queries on the submission timeline.
static _Atomic uint64_t known_completed_seq;
static void note_completed_seq(uint64_t seq) {
    uint64_t known = atomic_load_explicit(&known_completed_seq, memory_order_acquire);
    while (seq > known &&
           !atomic_compare_exchange_weak_explicit(&known_completed_seq, &known, seq,
                                                  memory_order_acq_rel, memory_order_acquire)) {}
}

uint64_t vk_completed_seq(void) {
    uint64_t v = 0;
    VK_CHECK(vkGetSemaphoreCounterValue(g_vk.dev, g_vk.timeline, &v));
    note_completed_seq(v);
    return v;
}

// (LARECOMP_VK_PROF) waits on the GPU by cause: the caller names it in wait_why just before waiting
static __thread const char *wait_why;
static struct { const char *why; uint64_t ns, n, recorder_ns, recorder_n; } wait_tab[12];
static pthread_mutex_t wait_tab_lock = PTHREAD_MUTEX_INITIALIZER;
static void wait_account(uint64_t ns, uint64_t recorder_start, uint64_t gpu_start) {
    const char *why = wait_why ? wait_why : "other";
    pthread_mutex_lock(&wait_tab_lock);
    for (int i = 0; i < 12; i++) {
        if (wait_tab[i].why && wait_tab[i].why != why) continue;
        wait_tab[i].why = why;
        wait_tab[i].ns += ns;
        wait_tab[i].n++;
        if (recorder_start) {
            wait_tab[i].recorder_ns += gpu_start - recorder_start;
            wait_tab[i].recorder_n++;
        }
        break;
    }
    pthread_mutex_unlock(&wait_tab_lock);
}

static void cq_resolve_done(uint64_t done);

void vk_wait_seq(uint64_t seq) {
    if (!seq) { wait_why = NULL; return; }
    if (seq <= atomic_load_explicit(&known_completed_seq, memory_order_acquire)) {
        wait_why = NULL;
        cq_resolve_done(seq);
        return;
    }
    uint64_t recorder_start = 0;
    if (seq > rec_submitted()) {  // not handed to the driver yet: the recorder first (a timeline value can't be waited for sooner)
        pthread_mutex_lock(&seq_lock);
        uint64_t issued = submit_seq;
        pthread_mutex_unlock(&seq_lock);
        if (seq > issued) {  // (not even queued: a caller's mistake - everything queued so far instead, logged)
            static int n;
            if (n++ < 5) LOG("[vk] wait for submission %llu, only %llu queued\n", (unsigned long long)seq, (unsigned long long)issued);
            seq = issued;
            if (!seq) { wait_why = NULL; return; }
        }
        if (prof) recorder_start = SDL_GetTicksNS();
        rec_wait_submitted(seq);
    }
    VkSemaphoreWaitInfo wi = {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO, .semaphoreCount = 1, .pSemaphores = &g_vk.timeline,
                              .pValues = &seq};
    uint64_t t0 = SDL_GetTicksNS();
    extern void rq_watch(const char *what, uint64_t arg);
    rq_watch("vkWaitSemaphores (GPU submission)", seq);
    VkResult r = vkWaitSemaphores(g_vk.dev, &wi, 10ull * 1000000000ull);
    rq_watch(NULL, 0);
    uint64_t waited = SDL_GetTicksNS() - t0;  // (the game thread's fence waits and the render thread's: atomic sums)
    __atomic_fetch_add(&stat_wait_ns, waited, __ATOMIC_RELAXED);
    __atomic_fetch_add(&cum_wait, waited, __ATOMIC_RELAXED);
    if (prof) wait_account(waited, recorder_start, t0);
    wait_why = NULL;
    // Callers recycle command buffers and allocations after this returns; a timeout is not completion.
    if (r == VK_TIMEOUT) FATAL("[vk] GPU did not finish submission %llu within 10 s; stopping before reusing in-flight resources\n",
                              (unsigned long long)seq);
    else if (r == VK_SUCCESS) {
        note_completed_seq(seq);
        cq_resolve_done(seq);  // (the game reads its timing counters after waiting)
    }
    else {
        extern void vk_devlost_dump(void);
        vk_devlost_dump();
        vk_device_fault_report();
        FATAL("vkWaitSemaphores: %d (device lost)\n", r);
    }
}

uint64_t vk_pending_seq(void) { return submit_seq + 1; }

// ---- the game's GPU timing counters (nvnCommandBufferReportCounter, two per frame)
// The game times its GPU work with these and drops to 30 fps when frames look slow. They used to get the host clock
// at translation time, so our command translation counted as GPU time: busy scenes (outdoors, ~400 draws) looked slow
// and the game locked itself at 30 even on fast GPUs, at any resolution. Now each counter also records a GPU
// timestamp at its place in the command stream; once that submission is done (the game waits on its fence before
// reading - on the Switch the GPU writes them too) the GPU time replaces the provisional host value, in the host
// clock's terms (offset calibrated at each resolve: a timestamp can't be later than the moment its submission is seen
// done). LARECOMP_VK_COUNTER=cpu: host clock only; =frozen: one value per presented frame (test); =legacy: the host
// clock in ns instead of GPU ticks, as before (test: reproduces the locked 30).
#define CQ_MAX 64
typedef struct { VkQueryPool pool; uint32_t n; uint64_t seq; uint64_t *out[CQ_MAX]; } CounterQ;
static CounterQ cq[SUBS];
static pthread_mutex_t cq_lock = PTHREAD_MUTEX_INITIALIZER;
static int64_t cq_offset;  // host ns - GPU ns (the smallest seen)
// Counter timestamps are in the Switch GPU's ticks (614.4 MHz): the game converts the difference to ns itself
// (x 625 / 384). Writing ns made every GPU time look 1.63x as long.
static uint64_t ns_to_gpu_ticks(uint64_t ns) { return (uint64_t)((unsigned __int128)ns * 384 / 625); }
static bool cq_calibrated;
static int counter_mode = -1;  // 0 cpu, 1 frozen, 2 gpu
static uint64_t stat_counters_gpu;

static int vk_counter_mode(void) {
    if (counter_mode < 0) {
        const char *e = getenv("LARECOMP_VK_COUNTER");
        counter_mode = e && !strcmp(e, "cpu") ? 0 : e && !strcmp(e, "frozen") ? 1 : e && !strcmp(e, "legacy") ? 3 : 2;
        if (counter_mode == 2 && !g_vk.props.limits.timestampComputeAndGraphics) counter_mode = 0;
    }
    return counter_mode;
}

// ---- frame pacing (runtime/nvn/pace.c): the game's 30 fps mode when frames don't fit 60, through these counters
static void cq_resolve(int i) {  // (cq_lock held) submission slot i is done: its counters get their GPU times
    CounterQ *q = &cq[i];
    if (!q->n) return;
    uint64_t t[CQ_MAX];
    if (vkGetQueryPoolResults(g_vk.dev, q->pool, 0, q->n, sizeof t, t, 8, VK_QUERY_RESULT_64_BIT) == VK_SUCCESS) {
        double per = g_vk.props.limits.timestampPeriod;
        int64_t cand = (int64_t)plat_now_ns() - (int64_t)((double)t[q->n - 1] * per);
        if (!cq_calibrated || cand < cq_offset) cq_offset = cand, cq_calibrated = true;
        static int log = -1;  // LARECOMP_LOG_COUNTER=1: the host (provisional) and GPU times of each counter
        if (log < 0) log = getenv("LARECOMP_LOG_COUNTER") != NULL;
        for (uint32_t k = 0; k < q->n; k++) {
            uint64_t gpu = ns_to_gpu_ticks((uint64_t)((int64_t)((double)t[k] * per) + cq_offset));
            if (log) LOG("[counter] seq %llu #%u at %llx host %.3f gpu %.3f ms\n", (unsigned long long)q->seq, k,
                         (unsigned long long)(uintptr_t)q->out[k], q->out[k][1] * 625.0 / 384 / 1e6, gpu * 625.0 / 384 / 1e6);
            if (overlap_on()) {
                // kept host side: the pair's span becomes the next end counter's reading (the game has read this pair
                // already - its fence wait returned a frame early - and may have reused the slot for the next frame)
                if (cq_last_out && q->out[k] - cq_last_out == 2 && gpu >= cq_last_ticks && gpu - cq_last_ticks < 614400000ull)
                    atomic_store(&g_last_gpu_frame_ticks, gpu - cq_last_ticks);  // (an end counter 16 bytes after its start; under a second)
                cq_last_out = q->out[k], cq_last_ticks = gpu;
            } else {
                q->out[k][1] = pace_end_counter(k ? q->out[k - 1] : NULL, q->out[k], gpu);
            }
        }
        stat_counters_gpu += q->n;
    }
    q->n = 0;
}

static void cq_resolve_done(uint64_t done) {  // every slot whose submission is done, in submission order
    pthread_mutex_lock(&cq_lock);
    for (;;) {
        int best = -1;
        for (int i = 0; i < SUBS; i++)
            if (cq[i].n && cq[i].seq <= done && (best < 0 || cq[i].seq < cq[best].seq)) best = i;
        if (best < 0) break;
        cq_resolve(best);
    }
    pthread_mutex_unlock(&cq_lock);
}

// ---- GPU timer (dynamic resolution, runtime/nvn/output_scale.c; and LARECOMP_VK_PROF's "gpu"): a timestamp at the
// start and the end of each submission's main command buffer, read when its ring slot comes round again (so a few
// submissions late; the controller averages half a second). Submissions overlap a little (the next one's commands
// may start before the previous one's end): their union is counted, the time the GPU was busy.
// The window image's submission (device.c: the game's image drawn into the window - FSR / scaling - and the menu) waits
// for the image, which can be a vsync's wait, so its start timestamp isn't its work's: it has a 3rd timestamp, written
// after the barrier that waits for the image (vk_gpu_timer_window_start), and its time is counted from there - in a
// total of its own (vk_gpu_split_ns): device.c adds it to what dynamic resolution sees unless
// LARECOMP_DYNRES_COUNT_PRESENT=0. Also per frame: the span from the GPU starting the frame's first game submission
// to the end of its window submission; span - game - window = the GPU idle / doing work no timestamp covers
// (uploads ahead of a submission's main command buffer, waiting for the window image).
static uint64_t gpu_total_ns, gpu_last_end;  // ns counted; (ticks) the latest submission end seen
static uint64_t gpu_win_ns, gpu_span_ns, gpu_frames, span_from;  // window submissions: ns, frame spans' ns, count; (ticks)
static bool gpu_timer_on;

static void gpu_timer_add(const uint64_t *t, bool skip, bool win) {
    double per = g_vk.props.limits.timestampPeriod;
    uint64_t t0 = t[0], t1 = t[1], tw = win ? t[2] : 0;
    if (g_vk.ts_bits < 64) { uint64_t m = (1ull << g_vk.ts_bits) - 1; t0 &= m, t1 &= m, tw &= m; }
    if (t1 < t0 || (t1 - t0) * per > 1e9) { span_from = 0; return; }  // (wrapped, or nonsense)
    if (gpu_last_end > t0 && (gpu_last_end - t0) * per > 1e9) gpu_last_end = 0;  // (the counter wrapped)
    if (span_from > t1 || (span_from && (t1 - span_from) * per > 1e9)) span_from = 0;
    uint64_t prev_end = gpu_last_end;
    uint64_t from = t0 > gpu_last_end ? t0 : gpu_last_end;
    if (t1 > gpu_last_end) gpu_last_end = t1;
    if (win) {  // from after the image was acquired (and the work before it ended), to the end
        if (tw >= t0 && tw <= t1) {
            uint64_t wf = tw > prev_end ? tw : prev_end;
            if (t1 > wf) {
                uint64_t ns = (uint64_t)((double)(t1 - wf) * per);
                __atomic_add_fetch(&gpu_win_ns, ns, __ATOMIC_RELAXED);
                if (prof) prof_win += ns;
            }
        }
        if (span_from && t1 > span_from) {
            uint64_t ns = (uint64_t)((double)(t1 - span_from) * per);
            __atomic_add_fetch(&gpu_span_ns, ns, __ATOMIC_RELAXED);
            __atomic_add_fetch(&gpu_frames, 1, __ATOMIC_RELAXED);
            if (prof) prof_span += ns, prof_wframes++;
        }
        span_from = 0;
        gpu_win_end = t1;
        return;
    }
    if (prof && !skip) {
        if (!span_from && gpu_win_end && t0 > gpu_win_end && (t0 - gpu_win_end) * per < 1e8) prof_between += (uint64_t)((double)(t0 - gpu_win_end) * per);
        else if (span_from && prev_end && t0 > prev_end && (t0 - prev_end) * per < 1e8) prof_idle += (uint64_t)((double)(t0 - prev_end) * per);
    }
    if (!span_from && !skip) span_from = from;  // the frame's first game submission (from where the GPU got to it)
    if (skip || t1 <= from) return;
    uint64_t ns = (uint64_t)((double)(t1 - from) * per);
    __atomic_add_fetch(&gpu_total_ns, ns, __ATOMIC_RELAXED);
    if (prof) prof_gpu += ns;
}

// GPU time of all counted submissions so far (ns); -1: no GPU timer on this device
int64_t vk_gpu_total_ns(void) { return gpu_timer_on ? (int64_t)__atomic_load_n(&gpu_total_ns, __ATOMIC_RELAXED) : -1; }
// (cumulative) out: game submissions' GPU ns, window submissions' GPU ns, frame spans' ns, frames with a span.
// false: no GPU timer.
bool vk_gpu_split_ns(uint64_t out[4]) {
    if (!gpu_timer_on) return false;
    out[0] = __atomic_load_n(&gpu_total_ns, __ATOMIC_RELAXED);
    out[1] = __atomic_load_n(&gpu_win_ns, __ATOMIC_RELAXED);
    out[2] = __atomic_load_n(&gpu_span_ns, __ATOMIC_RELAXED);
    out[3] = __atomic_load_n(&gpu_frames, __ATOMIC_RELAXED);
    return true;
}
// Frame pacing (pace.c): GPU time so far, the game's submissions and the window image's; -1: no GPU timer.
int64_t pace_gpu_ns(void) {
    uint64_t t[4];
    return vk_gpu_split_ns(t) ? (int64_t)(t[0] + t[1]) : -1;
}
uint64_t vk_cum_wait_ns(void) { return __atomic_load_n(&cum_wait, __ATOMIC_RELAXED); }  // (all vk_wait_seq waits so far)

static Sub *sub(void) {
    Sub *s = &subs[cur_sub];
    if (s->seq != submit_seq + 1) {  // slot reused: its previous submission must be done
        wait_why = "ring slot";
        uint64_t tw = prof ? SDL_GetTicksNS() : 0;
        vk_wait_seq(s->seq);
        if (prof) prof_slot_wait += SDL_GetTicksNS() - tw;
        if (s->ts) {  // GPU time of that submission
            uint64_t t[3], u[2];
            uint32_t nq = s->ts_win ? 3 : 2;
            if (vkGetQueryPoolResults(g_vk.dev, prof_qp, (uint32_t)cur_sub * 5, nq, sizeof t, t, 8, VK_QUERY_RESULT_64_BIT) == VK_SUCCESS)
                gpu_timer_add(t, s->ts_skip, s->ts_win);
            if (s->ts_up && vkGetQueryPoolResults(g_vk.dev, prof_qp, (uint32_t)cur_sub * 5 + 3, 2, sizeof u, u, 8, VK_QUERY_RESULT_64_BIT) == VK_SUCCESS &&
                u[1] >= u[0] && (u[1] - u[0]) * (double)g_vk.props.limits.timestampPeriod < 1e8)
                prof_upl += (uint64_t)((double)(u[1] - u[0]) * g_vk.props.limits.timestampPeriod), prof_upl_n++;
            s->ts = s->ts_skip = s->ts_win = false;
        }
        s->ts_up = false;
        rec_reset_pools(cur_sub);  // (its sets went with the submission; the recorder resets in order)
        pthread_mutex_lock(&seq_lock);
        s->main_begun = s->upload_begun = false;
        s->seq = submit_seq + 1;
        pthread_mutex_unlock(&seq_lock);
    }
    return s;
}

static void begin_cb(VkCommandBuffer *cb, bool *begun) {
    if (*begun) return;
    rec_BeginCommandBuffer(*cb);
    pthread_mutex_lock(&seq_lock);
    *begun = true;
    pthread_mutex_unlock(&seq_lock);
}

static void gp_mark(VkCommandBuffer cb, const char *fmt, ...);
// (gfast resident, below gfast_prepare) ranges held in gfast_buf across consecutive dispatches: any other command
// taken through vk_cmd is a flush point (their copy back to the heap first)
static int gres_ne;
static bool gres_hold;
static void gres_flush(VkCommandBuffer cb, int why);
VkCommandBuffer vk_cmd(void) {
    Sub *s = sub();
    if (!s->main_begun) {
        begin_cb(&s->main, &s->main_begun);
        ss_forget();  // (a new command buffer starts with no state)
        s->compute_pipeline = VK_NULL_HANDLE;
        s->compute_set = VK_NULL_HANDLE;
        if (vk_counter_mode() == 2) {  // this slot's timing counter queries (reset outside any render pass)
            CounterQ *q = &cq[cur_sub];
            if (!q->pool) {
                VkQueryPoolCreateInfo qi = {.sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO, .queryType = VK_QUERY_TYPE_TIMESTAMP,
                                            .queryCount = CQ_MAX};
                if (vkCreateQueryPool(g_vk.dev, &qi, NULL, &q->pool) != VK_SUCCESS) q->pool = VK_NULL_HANDLE;
            }
            pthread_mutex_lock(&cq_lock);
            q->n = 0;  // (resolved when the slot was freed: sub())
            q->seq = s->seq;
            pthread_mutex_unlock(&cq_lock);
            if (q->pool) rec_CmdResetQueryPool(s->main, q->pool, 0, CQ_MAX);
        }
        gp_mark(s->main, "(submission start; includes GPU idle before it)");
        if (prof_qp) {
            rec_CmdResetQueryPool(s->main, prof_qp, (uint32_t)cur_sub * 5, 3);
            rec_CmdWriteTimestamp2(s->main, VK_PIPELINE_STAGE_2_NONE, prof_qp, (uint32_t)cur_sub * 5);
            s->ts = true;
        }
    }
    if (gres_ne && !gres_hold) gres_flush(s->main, 0);
    return s->main;
}

// (device.c vk_frame_begin) the window image's submission: its work starts here, after the barrier that waits for the
// image (ALL_COMMANDS: after it, so not while the GPU waits for the image)
void vk_gpu_timer_window_start(void) {
    Sub *s = sub();
    if (!s->ts || s->ts_win) return;
    rec_CmdWriteTimestamp2(s->main, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, prof_qp, (uint32_t)cur_sub * 5 + 2);
    s->ts_win = true;
}

VkCommandBuffer vk_upload_cmd(void) {
    Sub *s = sub();
    if (!s->upload_begun) {
        begin_cb(&s->upload, &s->upload_begun);
        // after everything submitted before it: a submission's commands may start while the previous one's still run,
        // and these copies overwrite what those may read (textures being replaced, vertex cache pages)
        vk_full_barrier(s->upload);
        if (prof && prof_qp) {  // (profiling: the uploads' own GPU time, from here to their closing barrier)
            rec_CmdResetQueryPool(s->upload, prof_qp, (uint32_t)cur_sub * 5 + 3, 2);
            rec_CmdWriteTimestamp2(s->upload, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, prof_qp, (uint32_t)cur_sub * 5 + 3);
            s->ts_up = true;
        }
    }
    return s->upload;
}

void vk_full_barrier(VkCommandBuffer cb) {
    VkMemoryBarrier2 mb = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2, .srcStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
                           .srcAccessMask = VK_ACCESS_2_MEMORY_WRITE_BIT, .dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
                           .dstAccessMask = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT};
    VkDependencyInfo di = {.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .memoryBarrierCount = 1, .pMemoryBarriers = &mb};
    rec_CmdPipelineBarrier2(cb, &di);
}

static void ring_retire(void);
void vc_flush(void);

// ---- LARECOMP_GPUPROF_AT=<frame>: GPU time per pass / dispatch / copy of that frame, logged as "[gpuprof]".
// A timestamp (ALL_COMMANDS: after everything before it) at each mark; a row = the work since the previous mark.
bool g_gpuprof_frame;
static VkQueryPool gp_qp;
static int gp_n, gp_pend, gp_pend_tries;
// SwitchRecomp: room for a whole heavy frame (7-9k dispatches in big team attacks; 511 marks covered a fraction).
// Over GP_ROWS marks the report groups rows by shader / pass instead of listing each.
#define GP_MAX 12288
#define GP_ROWS 400
static char gp_label[GP_MAX][112];
static uint32_t gp_draws[GP_MAX];
// LARECOMP_VK_DEVLOST_TRACE=1: the last 64 GPU operations, dumped on device loss (with LARECOMP_SYNC_SUBMIT=1 the
// dump ends with the command list that faulted).
static char dl_ring[512][128];
static unsigned dl_n;
static int dl_on = -1;
static void dl_note(const char *fmt, ...) {
    if (dl_on < 0) dl_on = getenv("LARECOMP_VK_DEVLOST_TRACE") ? atoi(getenv("LARECOMP_VK_DEVLOST_TRACE")) : 0;
    if (!dl_on) return;
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(dl_ring[dl_n++ & 511], sizeof dl_ring[0], fmt, ap);
    va_end(ap);
}
void vk_dl_note_upload(void *img, uint32_t w, uint32_t h, uint32_t lv) { dl_note("  upload %p %ux%u lv%u", img, w, h, lv); }
void vk_devlost_dump(void) {
    if (!dl_on) return;
    LOG("[vk] last GPU operations before the device loss (oldest first):\n");
    for (unsigned i = dl_n > 512 ? dl_n - 512 : 0; i < dl_n; i++) LOG("[vk]   %s\n", dl_ring[i & 511]);
}
static void gp_mark(VkCommandBuffer cb, const char *fmt, ...) {
    if (!g_gpuprof_frame || gp_pend || gp_n >= GP_MAX - 1) return;  // (pend: the last capture's results not read yet)
    if (!gp_qp) {
        VkQueryPoolCreateInfo qi = {.sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO, .queryType = VK_QUERY_TYPE_TIMESTAMP, .queryCount = GP_MAX};
        if (vkCreateQueryPool(g_vk.dev, &qi, NULL, &gp_qp) != VK_SUCCESS) { g_gpuprof_frame = false; return; }
    }
    if (!gp_n) rec_CmdResetQueryPool(cb, gp_qp, 0, GP_MAX);
    rec_CmdWriteTimestamp2(cb, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, gp_qp, (uint32_t)gp_n);
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(gp_label[gp_n], sizeof gp_label[0], fmt, ap);
    va_end(ap);
    gp_draws[gp_n] = 0;
    gp_n++;
}
void renderer_flush(void);
// SwitchRecomp: the capture's results are read when the GPU has them (vk_gpuprof_poll, each present), not waited for
// here: the flush and wait stalled the game 45-70 ms two frames after every capture (profile mode's "GPU waits" hitches).
void vk_gpuprof_report(void) {
    if (!gp_n || gp_pend) return;
    gp_pend = 1; gp_pend_tries = 0;
}
// a row's group in a big capture: a dispatch by its shader ("dispatch cs <hash>"), anything else by its label
static void gp_key(const char *label, char *key, size_t n) {
    const char *cs = !strncmp(label, "dispatch", 8) ? strstr(label, " cs ") : NULL;
    if (cs) { const char *e = strstr(cs, " gmem"); int len = e ? (int)(e - cs) : (int)strlen(cs); snprintf(key, n, "dispatch%.*s", len, cs); }
    else snprintf(key, n, "%s", label);
}
void vk_gpuprof_poll(void) {
    if (!gp_pend) return;
    static uint64_t t[GP_MAX];
    VkResult r = vkGetQueryPoolResults(g_vk.dev, gp_qp, 0, (uint32_t)gp_n, sizeof(uint64_t) * (size_t)gp_n, t, 8, VK_QUERY_RESULT_64_BIT);
    if (r != VK_SUCCESS) {
        if (++gp_pend_tries > 600) { LOG("[gpuprof] results never arrived: dropped\n"); gp_n = 0; gp_pend = 0; }
        return;
    }
    gp_pend = 0;
    if (gp_n > GP_ROWS) {   // a heavy frame: totals by kind, then the most expensive shaders / passes
        double per = g_vk.props.limits.timestampPeriod / 1e6, total = (t[gp_n - 1] - t[0]) * per;
        enum { NG = 2048 };
        static char gk[NG][112]; static double gms[NG]; static uint32_t gcnt[NG], gdraw[NG];
        int ng = 0;
        double kind[4] = {0}; int kn[4] = {0};   // dispatches, passes, copies, the rest
        for (int i = 0; i + 1 < gp_n; i++) {
            double ms = (t[i + 1] - t[i]) * per;
            if (ms < 0 || ms > 1000) continue;
            const char *l = gp_label[i];
            int k = !strncmp(l, "dispatch", 8) ? 0 : !strncmp(l, "pass:", 5) ? 1 : strstr(l, "copy") ? 2 : 3;
            kind[k] += ms; kn[k]++;
            char key[112]; gp_key(l, key, sizeof key);
            int g = 0; while (g < ng && strcmp(gk[g], key)) g++;
            if (g == ng) { if (ng == NG) g = NG - 1; else { snprintf(gk[ng], sizeof gk[0], "%s", key); gms[ng] = 0; gcnt[ng] = gdraw[ng] = 0; ng++; } }
            gms[g] += ms; gcnt[g]++; gdraw[g] += gp_draws[i];
        }
        LOG("[gpuprof] %d marks, %.2f ms first to last (a heavy frame: grouped; a timestamp after every step serialises the GPU, "
            "so the whole is slower than an unprofiled frame - the shares are what count)\n", gp_n, total);
        LOG("[gpuprof] by kind: dispatches %.2f ms (%d), passes %.2f ms (%d), copies %.2f ms (%d), other %.2f ms (%d)\n",
            kind[0], kn[0], kind[1], kn[1], kind[2], kn[2], kind[3], kn[3]);
        for (int r2 = 0; r2 < 30 && r2 < ng; r2++) {   // the 30 biggest groups, largest first
            int best = -1; for (int g = 0; g < ng; g++) if (gcnt[g] && (best < 0 || gms[g] > gms[best])) best = g;
            if (best < 0) break;
            LOG("[gpuprof] top %2d: %7.3f ms %5.1f%%  x%u  %s%s", r2 + 1, gms[best], 100 * gms[best] / (total > 0 ? total : 1), gcnt[best], gk[best], gdraw[best] ? "" : "\n");
            if (gdraw[best]) LOG(", %u draws\n", gdraw[best]);
            gcnt[best] = 0;
        }
        gp_n = 0;
        return;
    }
    {
        double per = g_vk.props.limits.timestampPeriod / 1e6, total = (t[gp_n - 1] - t[0]) * per;
        LOG("[gpuprof] %d marks, %.2f ms first to last (rows: the work after each mark, until the next)\n", gp_n, total);
        for (int i = 0; i + 1 < gp_n; i++) {
            double ms = (t[i + 1] - t[i]) * per;
            LOG("[gpuprof] %6.3f ms %5.1f%%  %s%s", ms, 100 * ms / (total > 0 ? total : 1), gp_label[i], gp_draws[i] ? "" : "\n");
            if (gp_draws[i]) LOG(", %u draws\n", gp_draws[i]);
        }
    }
    gp_n = 0;
}

// Submit the pending work (if any). wait/signal: binary semaphores for presentation (may be null).
void vk_submit_extra(VkSemaphore wait, VkSemaphore signal, VkCommandBuffer extra) {
    (void)extra;
    vk_end_pass();
    Sub *s = sub();
    if (!s->main_begun && !s->upload_begun && !wait && !signal) return;
    VkCommandBufferSubmitInfo cbs[2];
    int n = 0;
    vc_flush();
    if (s->upload_begun) {
        vk_full_barrier(s->upload);  // uploads complete before anything in the main buffer reads them
        if (s->ts_up) rec_CmdWriteTimestamp2(s->upload, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, prof_qp, (uint32_t)cur_sub * 5 + 4);
        rec_EndCommandBuffer(s->upload);
        cbs[n++] = (VkCommandBufferSubmitInfo){.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO, .commandBuffer = s->upload};
    }
    vk_cmd();  // (an empty main buffer still carries the semaphores)
    s->ts_skip = wait != VK_NULL_HANDLE;
    if (s->ts_win && !s->ts_skip) s->ts_win = false;  // (not the window image's after all: counted as game work)
    if (s->ts) rec_CmdWriteTimestamp2(s->main, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, prof_qp, (uint32_t)cur_sub * 5 + 1);
    rec_EndCommandBuffer(s->main);
    cbs[n++] = (VkCommandBufferSubmitInfo){.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO, .commandBuffer = s->main};
    VkSemaphoreSubmitInfo sig[2] = {{.sType = VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO, .semaphore = g_vk.timeline,
                                     .value = submit_seq + 1, .stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT},
                                    {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO, .semaphore = signal,
                                     .stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT}};
    VkSemaphoreSubmitInfo wt = {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO, .semaphore = wait,
                                .stageMask = VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT};
    VkSubmitInfo2 si = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO_2, .commandBufferInfoCount = (uint32_t)n, .pCommandBufferInfos = cbs,
                        .signalSemaphoreInfoCount = signal ? 2 : 1, .pSignalSemaphoreInfos = sig,
                        .waitSemaphoreInfoCount = wait ? 1 : 0, .pWaitSemaphoreInfos = &wt};
    dl_note("submit %llu", (unsigned long long)submit_seq + 1);
    rec_QueueSubmit2(&si, submit_seq + 1);  // (the recorder: in order with the commands; its vkQueueSubmit2 time is in RecStats)
    pthread_mutex_lock(&seq_lock);
    submit_seq++;
    cur_sub = (cur_sub + 1) % SUBS;
    pthread_mutex_unlock(&seq_lock);
    passes_in_sub = 0;
    stat_flushes++;
    cum_submits++;
    ring_retire();
    vk_collect_dead();
    if (signal) gc_frame();  // (a present: once a frame)
}

void renderer_submit(void) { vk_submit_extra(VK_NULL_HANDLE, VK_NULL_HANDLE, VK_NULL_HANDLE); }

// LARECOMP_GPU_OVERLAP_DEPTH=2: the game's frame fence is waited two frames late (three frames of GPU work may be
// queued; the CPU can run ahead through a slow GPU frame). 1 (default): one frame late, as above.
static uint64_t deferred_more[4];  // (seq_lock; depth > 1) older deferred fences, oldest first
static int ndeferred_more;
static int overlap_depth(void) {
    static int d = 0;
    if (!d) {
        const char *e = getenv("LARECOMP_GPU_OVERLAP_DEPTH");
        int v = e ? atoi(e) : 1;
        d = v < 1 ? 1 : v > 3 ? 3 : v;
        if (d > 1) LOG("[vk] GPU overlap depth %d (the game's frame fence waited %d frames late)\n", d, d);
    }
    return d;
}

static int dq_n;
static void overlap_clear(void) {  // (a full wait was made: everything queued so far is done)
    pthread_mutex_lock(&seq_lock);
    deferred_seq = 0;
    ndeferred_more = 0;
    dq_n = 0;
    pthread_mutex_unlock(&seq_lock);
}

// (overlap, depth > 1; seq_lock held) as overlap_defer with up to depth fences deferred: the newest in *deferred,
// older ones in deferred_more. A newer fence is deferred; once more than depth are, the oldest is waited for.
static uint64_t overlap_defer_n(uint64_t seq, uint64_t done, uint64_t *deferred, int depth) {
    uint64_t q[5]; int n = 0;
    for (int i = 0; i < ndeferred_more; i++) q[n++] = deferred_more[i];
    if (*deferred) q[n++] = *deferred;
    uint64_t w = 0;
    if (seq <= done) {
        int k = 0;  // drop the complete ones
        for (int i = 0; i < n; i++) if (q[i] > done) q[k++] = q[i];
        n = k;
    } else if (!n || seq > q[n - 1]) {  // a newer fence: deferred; past the depth the oldest is waited for now
        q[n++] = seq;
        if (n > depth) {
            w = q[0] > done ? q[0] : 0;
            for (int i = 1; i < n; i++) q[i - 1] = q[i];
            n--;
        }
    } else {  // a deferred fence again, or an older one: a real wait on it; the ones up to it are done then
        w = seq;
        int k = 0;
        for (int i = 0; i < n; i++) if (q[i] > seq) q[k++] = q[i];
        n = k;
    }
    *deferred = n ? q[n - 1] : 0;
    ndeferred_more = n ? n - 1 : 0;
    for (int i = 0; i < ndeferred_more; i++) deferred_more[i] = q[i];
    return w;
}

// (overlap, depth > 1; seq_lock held) SwitchRecomp: the depth in game frames rather than fences. MUA3 waits on 2-3
// fences a frame (a mid-frame one and the frame's), so a depth of two fences was less than one frame: in fights the
// game thread waited ~10 ms a frame for GPU work of the frame it was still building, and CPU and GPU took turns
// (4K: 20 ms frames on 14 ms of GPU). Here each deferred fence keeps the game frame it was waited in; a wait in frame F
// waits for the newest deferred fence of frame F-depth or older, so the GPU keeps the same at most `depth` frames
// queued as with one fence a frame. LARECOMP_GPU_OVERLAP_FENCES=1: the old count in fences.
#define DEFER_MAX 64
static uint64_t stat_rewaits;  // (stats) deferred fences waited for again, answered by their frame
static uint64_t dq_seq[DEFER_MAX], dq_frame[DEFER_MAX];
static int dq_n;
static uint64_t overlap_defer_frames(uint64_t seq, uint64_t done, uint64_t frame, int depth) {
    int k = 0;  // drop the complete ones
    for (int i = 0; i < dq_n; i++) if (dq_seq[i] > done) { dq_seq[k] = dq_seq[i]; dq_frame[k] = dq_frame[i]; k++; }
    dq_n = k;
    if (seq <= done) return 0;
    uint64_t w = 0;
    if (!dq_n || seq > dq_seq[dq_n - 1]) {  // a newer fence: deferred
        if (dq_n == DEFER_MAX) { w = dq_seq[0]; for (int i = 1; i < dq_n; i++) { dq_seq[i - 1] = dq_seq[i]; dq_frame[i - 1] = dq_frame[i]; } dq_n--; }
        dq_seq[dq_n] = seq; dq_frame[dq_n] = frame; dq_n++;
    } else {  // a fence waited for again: a deferred one counts from its own frame, as the first time (MUA3 waits on
              // the previous frame's fence twice a frame; a real wait there emptied the GPU queue every frame: 3.5-5 ms
              // of GPU idle between frames at 4K). An older one not deferred: a real wait. LARECOMP_GPU_REWAIT=1: real.
        static int rewait = -1;
        if (rewait < 0) rewait = getenv("LARECOMP_GPU_REWAIT") ? 1 : 0;
        int j = 0;
        while (j < dq_n && dq_seq[j] < seq) j++;
        if (rewait || j == dq_n || dq_seq[j] != seq) w = seq;
        else stat_rewaits++;
    }
    for (int i = 0; i < dq_n; i++) if (dq_frame[i] + (uint64_t)depth <= frame && dq_seq[i] > w) w = dq_seq[i];
    if (w) {  // the ones up to it are done after the wait
        k = 0;
        for (int i = 0; i < dq_n; i++) if (dq_seq[i] > w) { dq_seq[k] = dq_seq[i]; dq_frame[k] = dq_frame[i]; k++; }
        dq_n = k;
    }
    return w > done ? w : 0;
}

void renderer_flush(void) {
    renderer_submit();
    if (!wait_why) wait_why = "flush";
    vk_wait_seq(submit_seq);
    overlap_clear();
}

// The latest submission the driver has (rqueue.h): with the recorder, behind renderer_issued_seq until it catches up.
uint64_t renderer_submit_seq(void) { return rec_submitted(); }

// The latest submission this backend queued (rqueue.c: an item's work ends with it; renderer_wait_seq waits for the
// recorder to hand it to the driver, then for the GPU)
uint64_t renderer_issued_seq(void) {
    pthread_mutex_lock(&seq_lock);
    uint64_t s = submit_seq;
    pthread_mutex_unlock(&seq_lock);
    return s;
}

void renderer_sync(void) {
    pthread_mutex_lock(&seq_lock);
    uint64_t s = submit_seq;
    pthread_mutex_unlock(&seq_lock);
    wait_why = "QueueFinish / sync all";
    vk_wait_seq(s);
    overlap_clear();
}

// (overlap) The game's SyncWait on submission seq: done is the latest complete submission, *deferred the one a previous
// call returned early for (0: none). Returns the submission to wait for now (0: none); updates *deferred. A fence
// that is complete is never waited for; a newer fence than the deferred one waits for the deferred one and takes its
// place; the deferred fence itself, or an older one, is waited for. (tools/test_vulkan_overlap.py)
static uint64_t overlap_defer(uint64_t seq, uint64_t done, uint64_t *deferred) {
    uint64_t prev = *deferred;
    if (seq <= done) {  // complete (in order: a deferred one no newer than it is complete too)
        if (seq >= prev) *deferred = 0;
        return 0;
    }
    if (seq > prev) {  // a newer fence: the deferred one is waited for now, this one at the next call
        *deferred = seq;
        return prev > done ? prev : 0;
    }
    if (seq == prev) *deferred = 0;  // the deferred fence again, or an older one: a real wait on it
    return seq;
}

uint64_t renderer_fence_seq(void) {
    pthread_mutex_lock(&seq_lock);
    Sub *s = &subs[cur_sub];
    // A reused slot still has its old begun flags until sub() prepares it. An empty queue fence must refer to
    // the last submission, not a future value that submit's empty-work fast path will never signal.
    bool pending = s->seq == submit_seq + 1 && (s->main_begun || s->upload_begun);
    uint64_t q = submit_seq + (pending ? 1 : 0);
    pthread_mutex_unlock(&seq_lock);
    return q;
}

void renderer_wait_seq(uint64_t seq) {
    if (!seq) return;
    pthread_mutex_lock(&seq_lock);
    uint64_t s = submit_seq;
    pthread_mutex_unlock(&seq_lock);
    wait_why = seq > s ? "SyncWait (fence not submitted yet)" : "SyncWait";
    if (seq > s) seq = s;  // not queued yet (other thread): everything queued so far (vk_wait_seq: the recorder, then the GPU)
    if (overlap_on()) {  // (see deferred_seq) wait for the fence deferred last time, defer this one
        uint64_t done = vk_completed_seq();  // (the timeline's value: a submission the recorder hasn't made yet isn't done)
        pthread_mutex_lock(&seq_lock);
        int depth = overlap_depth();
        static int by_fences = -1;
        if (by_fences < 0) by_fences = getenv("LARECOMP_GPU_OVERLAP_FENCES") ? 1 : 0;
        extern uint64_t renderer_present_count(void);
        uint64_t w = depth > 1 && !by_fences ? overlap_defer_frames(seq, done, renderer_present_count(), depth)
                   : depth > 1 ? overlap_defer_n(seq, done, &deferred_seq, depth) : overlap_defer(seq, done, &deferred_seq);
        pthread_mutex_unlock(&seq_lock);
        if (!w) {
            __atomic_fetch_add(&stat_deferred, 1, __ATOMIC_RELAXED);  // (the game thread; stats read on the render thread)
            wait_why = NULL;
            cq_resolve_done(done);  // (the game reads its timing counters now: what is complete so far)
            return;
        }
        seq = w;
    }
    vk_wait_seq(seq);
}

// A descriptor set for the pending submission (record.c: the slot's pools, allocated in batches per layout). With
// the recorder on it is a stand-in, to be written and bound through rec_* only, and only for this submission.
VkDescriptorSet vk_alloc_set(VkDescriptorSetLayout layout) {
    sub();
    return rec_alloc_set(cur_sub, layout);
}

// ================================================================== transient memory ring
// 64 MB host-visible chunks (device-local when the GPU exposes resizable BAR); a chunk is reused once every
// submission that allocated from it has completed. Without resizable BAR the device-local host-visible memory is a
// small window (256 MB on a GTX 1060): once it's full, later chunks go to system memory (issue #45: it stopped the
// game with "out of device memory").
#define CHUNK_SIZE (64ull << 20)
typedef struct { VkBuffer buf; VmaAllocation mem; uint8_t *ptr; uint64_t size, used, seq; } Chunk;
static Chunk *chunks;
static int nchunks, active = -1;

static int new_chunk(uint64_t size) {
    chunks = realloc(chunks, (nchunks + 1) * sizeof *chunks);
    Chunk *c = &chunks[nchunks];
    memset(c, 0, sizeof *c);
    VkBufferCreateInfo bi = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = size,
                             .usage = VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT |
                                      VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT |
                                      VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT};
    VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO,
                                  .flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT};
    static bool sysmem;  // (the device-local window ran out: system memory from then on)
    // Without resizable BAR the device-local host-visible window is ~256 MB, shared with other programs and the driver:
    // two 64 MB chunks took 128 of its 132 MB in use while its budget fell to 81 MB (RTX 3080 Ti), and a GTX 1060 ran
    // out (issue #45). A chunk goes there only while the window's use stays under half its budget; past that, system
    // memory (~1 ms more GPU time a frame on a 3080 Ti at 1x). The first chunks, which most frames use, stay fast.
    // LARECOMP_VK_RING_BAR=1: no budget check.
    bool spill = false;
    if (!sysmem && !getenv("LARECOMP_VK_RING_BAR")) {
        uint32_t type;
        if (vmaFindMemoryTypeIndexForBufferInfo(g_vk.vma, &bi, &ai, &type) == VK_SUCCESS) {
            const VkPhysicalDeviceMemoryProperties *mp;
            vmaGetMemoryProperties(g_vk.vma, &mp);
            uint32_t heap = mp->memoryTypes[type].heapIndex;
            VmaBudget bud[VK_MAX_MEMORY_HEAPS];
            vmaGetHeapBudgets(g_vk.vma, bud);
            spill = (mp->memoryTypes[type].propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT) &&
                    bud[heap].usage + size > bud[heap].budget / 2;
            static bool logged;
            if (spill && !logged) {
                logged = true;
                LOG("[vk] transient ring: device-local window %llu of %llu MB budget in use: new chunks in system memory\n",
                    (unsigned long long)(bud[heap].usage >> 20), (unsigned long long)(bud[heap].budget >> 20));
            }
        }
    }
    if (sysmem || spill || getenv("LARECOMP_VK_RING_SYSMEM")) ai.usage = VMA_MEMORY_USAGE_AUTO_PREFER_HOST;  // (test: a GPU without resizable BAR)
    VmaAllocationInfo info;
    VkResult r = vmaCreateBuffer(g_vk.vma, &bi, &ai, &c->buf, &c->mem, &info);
    bool moved = false;
    // (a driver may report the full window as out of host memory too; if memory is really gone, the retry fails as well)
    if ((r == VK_ERROR_OUT_OF_DEVICE_MEMORY || r == VK_ERROR_OUT_OF_HOST_MEMORY) && ai.usage != VMA_MEMORY_USAGE_AUTO_PREFER_HOST) {
        LOG("[vk] transient ring: device-local memory full after %d chunks, system memory from now on\n", nchunks);
        vk_log_memory("ring chunk failed");
        sysmem = moved = true;
        ai.usage = VMA_MEMORY_USAGE_AUTO_PREFER_HOST;
        r = vmaCreateBuffer(g_vk.vma, &bi, &ai, &c->buf, &c->mem, &info);
    }
    if (r != VK_SUCCESS) {  // (system memory too: vk_transient waits for a chunk to come free instead - issue #45)
        LOG("[vk] transient ring: no memory for chunk %d (%llu MB, error %d)\n", nchunks, (unsigned long long)(size >> 20), r);
        vk_log_memory("ring chunk failed");
        return -1;
    }
    c->ptr = info.pMappedData;
    c->size = size;
    static bool spilled;  // (the first chunk in system memory: logged too)
    if (!nchunks || moved || (spill && !spilled)) {  // where the ring lives: device-local (resizable BAR) or system memory read across PCIe
        if (spill) spilled = true;
        VkMemoryPropertyFlags f;
        vmaGetMemoryTypeProperties(g_vk.vma, info.memoryType, &f);
        LOG("[vk] transient ring: memory type %u (%s%s%s)\n", info.memoryType, f & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT ? "device-local " : "system memory ",
            f & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT ? "host-visible " : "", f & VK_MEMORY_PROPERTY_HOST_CACHED_BIT ? "cached" : "");
    }
    return nchunks++;
}

static void ring_retire(void) {}  // chunks are recycled lazily in vk_transient

VkSpan vk_transient(uint64_t size, uint64_t align) {
    if (align < 16) align = 16;
    uint64_t pending = vk_pending_seq();
    if (active >= 0) {
        Chunk *c = &chunks[active];
        uint64_t off = (c->used + align - 1) & ~(align - 1);
        if (off + size <= c->size) {
            c->used = off + size;
            c->seq = pending;
            stat_upload_bytes += size;
            return (VkSpan){c->buf, off, c->ptr + off};
        }
    }
    uint64_t done = vk_completed_seq();
    int pick = -1;
    for (int i = 0; i < nchunks; i++)
        if (i != active && chunks[i].seq <= done && chunks[i].size >= size) { pick = i; break; }
    if (pick < 0) pick = new_chunk(size > CHUNK_SIZE ? size : CHUNK_SIZE);
    if (pick < 0) {  // no memory for another chunk (a GTX 1060 with 6 GB: issue #45): wait for the work already submitted,
        // which frees the chunks only it used, and take one of those (the recording in progress keeps its own)
        vk_wait_seq(submit_seq);
        done = vk_completed_seq();
        for (int i = 0; i < nchunks; i++)
            if (i != active && chunks[i].seq <= done && chunks[i].size >= size) { pick = i; break; }
        if (pick < 0) FATAL("the graphics card ran out of memory for uploads (%llu MB needed, %d chunks in use)\n",
                            (unsigned long long)(size >> 20), nchunks);
        static int nlog;
        if (nlog++ < 5) LOG("[vk] transient ring: reused chunk %d after waiting for the GPU\n", pick);
    }
    active = pick;
    chunks[pick].used = size;
    chunks[pick].seq = pending;
    stat_upload_bytes += size;
    return (VkSpan){chunks[pick].buf, 0, chunks[pick].ptr};
}

// GPU -> CPU copies: the ring is write-combined (often device-local over the BAR), where CPU reads crawl (a
// 1280x720 screenshot took 7 s). Readbacks use one host-cached buffer instead. Every user waits for the GPU and
// reads the data before the next readback (render thread), so a single grow-only buffer suffices.
VkSpan vk_readback(uint64_t size) {
    static VkBuffer buf;
    static VmaAllocation mem;
    static uint8_t *ptr;
    static uint64_t cap;
    if (size > cap) {
        if (buf) { vk_wait_seq(submit_seq); vmaDestroyBuffer(g_vk.vma, buf, mem); }
        cap = (size + (16 << 20) - 1) & ~((16ull << 20) - 1);
        VkBufferCreateInfo bi = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = cap, .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT};
        VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_HOST,
                                      .flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT};
        VmaAllocationInfo info;
        VK_CHECK(vmaCreateBuffer(g_vk.vma, &bi, &ai, &buf, &mem, &info));
        ptr = info.pMappedData;
    }
    return (VkSpan){buf, 0, ptr};
}

VkSpan vk_transient_copy(const void *data, uint64_t size, uint64_t align) {
    VkSpan s = vk_transient(size ? size : 16, align);
    if (size) memcpy(s.ptr, data, size);
    return s;
}

// Per-draw constants that usually repeat the previous draw's (scale table, tint, driver constants): reuse that copy
// while it's identical, within one submission. slot: one per kind of data.
enum { DEDUPE_RSCALE_V, DEDUPE_RSCALE_F, DEDUPE_TINT, DEDUPE_DRV_V, DEDUPE_DRV_F, DEDUPE_DRV_C, DEDUPE_SLOTS };
static VkSpan copy_dedupe(int slot, const void *data, uint64_t size, uint64_t align) {
    static struct { uint64_t seq, size; uint8_t data[0x800]; VkSpan span; } last[DEDUPE_SLOTS];
    uint64_t seq = vk_pending_seq();
    if (size > sizeof last[0].data) return vk_transient_copy(data, size, align);
    if (last[slot].seq == seq && last[slot].size == size && !memcmp(last[slot].data, data, size)) return last[slot].span;
    VkSpan s = vk_transient_copy(data, size, align);
    last[slot].seq = seq; last[slot].size = size; memcpy(last[slot].data, data, size); last[slot].span = s;
    return s;
}

// Guest memory copied once per submission: draws binding the same range share the copy.
#define GCOPY_TAB 4096
static struct { uint64_t addr, size, seq; VkSpan span; uint64_t scanned; } gcopy[GCOPY_TAB];  // (scanned: heap size then, 0 not)
static uint64_t gcopy_gen;  // bumped to drop every shared copy (guest memory written mid-list)
static void guest_copy_flush(void) { gcopy_gen++; }
// scan: (lazy heap chunks, a uniform buffer of a shader with global memory) the range is also scanned for heap
// pointers (gc_scan_pointers), once per shared copy: its contents can't change while the copy is shared (again if the
// heap grew since: pointers past its end were passed over).
static bool gc_scan_needed(void);
static uint64_t prof_scan_calls, prof_scan_bytes, prof_scan_skipped;  // (VK_PROF, lazy chunks) pointer scans
static VkSpan guest_copy_ex(uint64_t addr, uint64_t size, bool scan) {
    uint64_t seq = vk_pending_seq() + (gcopy_gen << 40), h = (addr * 0x9E3779B97F4A7C15ull) ^ (size * 0xC2B2AE3D27D4EB4Full);
    uint32_t slot = (uint32_t)(h ^ (h >> 32)) & (GCOPY_TAB - 1);
    bool hit = gcopy[slot].seq == seq && gcopy[slot].addr == addr && gcopy[slot].size == size;
    uint64_t heap = 0;
    if (scan) {
        heap = gmem_heap_size();
        if ((!hit || gcopy[slot].scanned != heap) && gc_scan_needed()) gc_scan_pointers((const uint32_t *)swr_las_pointer(addr), size);
        else prof_scan_skipped++;
    }
    if (hit) {
        if (scan) gcopy[slot].scanned = heap;
        return gcopy[slot].span;
    }
    VkSpan s = vk_transient_copy(swr_las_pointer(addr), size, 256);
    gcopy[slot].addr = addr; gcopy[slot].size = size; gcopy[slot].seq = seq; gcopy[slot].span = s; gcopy[slot].scanned = heap;
    return s;
}
static VkSpan guest_copy(uint64_t addr, uint64_t size) { return guest_copy_ex(addr, size, false); }

// ================================================================== worker threads (shader / pipeline builds)
// First-use compiles run off the render thread; draws needing them are skipped until ready (as on Metal).
// LARECOMP_SYNC_SHADERS=1 builds on first use, blocking (deterministic tests).
typedef struct Job { void (*fn)(void *); void *arg; struct Job *next; } Job;
static Job *jobs_head, *jobs_tail;
static pthread_mutex_t jobs_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t jobs_cond = PTHREAD_COND_INITIALIZER;
// SwitchRecomp: the background shader preparation (renderer_prepare, 8000+ records at every start) has its own queue,
// taken only when the game's own builds are done and by at most prep_max workers at once. In one first-in-first-out
// queue the game's boot shaders sat behind the whole preparation and the start logo came ~20 s in, the workers
// compiling at full priority on every core the game's loading threads wanted.
static Job *pjobs_head, *pjobs_tail;
static int prep_running, prep_max = 2;

static void *worker(void *a) {
    (void)a;
    for (;;) {
        pthread_mutex_lock(&jobs_lock);
        while (!jobs_head && !(pjobs_head && prep_running < prep_max)) pthread_cond_wait(&jobs_cond, &jobs_lock);
        Job *j;
        bool prep = !jobs_head;
        if (!prep) { j = jobs_head; jobs_head = j->next; if (!jobs_head) jobs_tail = NULL; }
        else { j = pjobs_head; pjobs_head = j->next; if (!pjobs_head) pjobs_tail = NULL; prep_running++; }
        pthread_mutex_unlock(&jobs_lock);
        j->fn(j->arg);
        free(j);
        if (prep) { pthread_mutex_lock(&jobs_lock); prep_running--; pthread_cond_signal(&jobs_cond); pthread_mutex_unlock(&jobs_lock); }
    }
    return NULL;
}

static bool sync_shaders(void) {
    static int v = -1;
    if (v < 0) v = getenv("LARECOMP_SYNC_SHADERS") != NULL;
    return v;
}

// Shader translation: one dedicated thread (the translator isn't re-entrant - translate.c's RSC2 string ring - and
// translating on the game thread cost up to ~90 ms per frame on entering an area). Compiles go on to the workers.
static pthread_mutex_t translate_lock = PTHREAD_MUTEX_INITIALIZER;  // (compute shaders translate on the game thread)
static Job *tjobs_head, *tjobs_tail;
static pthread_mutex_t tjobs_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t tjobs_cond = PTHREAD_COND_INITIALIZER;
static void *translator(void *a) {
    (void)a;
    for (;;) {
        pthread_mutex_lock(&tjobs_lock);
        while (!tjobs_head) pthread_cond_wait(&tjobs_cond, &tjobs_lock);
        Job *j = tjobs_head;
        tjobs_head = j->next;
        if (!tjobs_head) tjobs_tail = NULL;
        pthread_mutex_unlock(&tjobs_lock);
        j->fn(j->arg);
        free(j);
    }
    return NULL;
}
static bool sync_shaders(void);
static void run_translate(void (*fn)(void *), void *arg) {
    if (sync_shaders()) { fn(arg); return; }
    static bool started;
    if (!started) { started = true; pthread_t t; pthread_create(&t, NULL, translator, NULL); }
    Job *j = malloc(sizeof *j);
    j->fn = fn; j->arg = arg; j->next = NULL;
    pthread_mutex_lock(&tjobs_lock);
    if (tjobs_tail) tjobs_tail->next = j; else tjobs_head = j;
    tjobs_tail = j;
    pthread_cond_signal(&tjobs_cond);
    pthread_mutex_unlock(&tjobs_lock);
}

// SwitchRecomp: a thread waiting for one build takes that build's queued job and runs it itself (true: it ran one).
// The queues are first in, first out: in play a draw's pipeline sat behind dozens of other builds and the game
// waited up to 3 s for it, longer than LARECOMP_SYNC_SHADERS ever did. Translation stays under translate_lock.
static bool steal_queued(Job **head, Job **tail, pthread_mutex_t *lock, void *arg) {
    pthread_mutex_lock(lock);
    Job *prev = NULL, *j = *head;
    while (j && j->arg != arg) { prev = j; j = j->next; }
    if (j) {
        if (prev) prev->next = j->next; else *head = j->next;
        if (*tail == j) *tail = prev;
    }
    pthread_mutex_unlock(lock);
    if (!j) return false;
    j->fn(j->arg);
    free(j);
    return true;
}
static bool steal_build(void *arg) {
    return steal_queued(&tjobs_head, &tjobs_tail, &tjobs_lock, arg) || steal_queued(&jobs_head, &jobs_tail, &jobs_lock, arg) ||
           steal_queued(&pjobs_head, &pjobs_tail, &jobs_lock, arg);
}
// The bounded alternative (LARECOMP_BUILD_WAIT_MS set): the build moves to the front of its queue, for the next free
// worker (or the translator), and the waiting thread never runs it itself - a build can take 20-150 ms, which is
// exactly the freeze the budget is there to avoid. True: it was queued (and is now first).
static bool promote_queued(Job **head, Job **tail, pthread_mutex_t *lock, pthread_cond_t *cond, void *arg) {
    pthread_mutex_lock(lock);
    Job *prev = NULL, *j = *head;
    while (j && j->arg != arg) { prev = j; j = j->next; }
    if (j && prev) {
        prev->next = j->next;
        if (*tail == j) *tail = prev;
        j->next = *head;
        *head = j;
        pthread_cond_signal(cond);
    }
    pthread_mutex_unlock(lock);
    return j != NULL;
}
static bool build_budgeted(void) {
    static int v = -1;
    if (v < 0) v = getenv("LARECOMP_BUILD_WAIT_MS") != NULL;
    return v;
}
static void promote_build(void *arg) {
    if (promote_queued(&tjobs_head, &tjobs_tail, &tjobs_lock, &tjobs_cond, arg)) return;
    if (promote_queued(&jobs_head, &jobs_tail, &jobs_lock, &jobs_cond, arg)) return;
    // a prepared build the game now needs: from the preparation's queue to the front of the game's
    pthread_mutex_lock(&jobs_lock);
    Job *prev = NULL, *j = pjobs_head;
    while (j && j->arg != arg) { prev = j; j = j->next; }
    if (j) {
        if (prev) prev->next = j->next; else pjobs_head = j->next;
        if (pjobs_tail == j) pjobs_tail = prev;
        j->next = jobs_head; jobs_head = j;
        if (!jobs_tail) jobs_tail = j;
        pthread_cond_signal(&jobs_cond);
    }
    pthread_mutex_unlock(&jobs_lock);
}

static void workers_create(void);
static void workers_start(void) {
    static pthread_once_t once = PTHREAD_ONCE_INIT;
    pthread_once(&once, workers_create);
}
static void run_job(void (*fn)(void *), void *arg) {
    if (sync_shaders()) { fn(arg); return; }
    workers_start();
    Job *j = malloc(sizeof *j);
    j->fn = fn; j->arg = arg; j->next = NULL;
    pthread_mutex_lock(&jobs_lock);
    if (jobs_tail) jobs_tail->next = j; else jobs_head = j;
    jobs_tail = j;
    pthread_cond_signal(&jobs_cond);
    pthread_mutex_unlock(&jobs_lock);
}
static void workers_create(void) {
    {
        // first entry into an area builds dozens of pipelines at once: use most of the CPU (draws wait for them)
        int n = plat_cpu_count();  // (the process's affinity mask: a process held to a few cores, few workers)
        if (n <= 0) n = SDL_GetNumLogicalCPUCores();
        bool all = getenv("LARECOMP_PREP_ALL") != NULL;  // (FUA3.exe --prepare-shaders: nothing else runs, every core prepares)
        if (!all) n -= 4;
        if (n < 4) n = 4;
        if (n > 16) n = 16;
        for (int i = 0; i < n; i++) { pthread_t t; pthread_create(&t, NULL, worker, NULL); }
        prep_max = all ? n : n / 4 < 1 ? 1 : n / 4;  // (8 workers here: 2 for the preparation)
    }
}
static void run_prep_job(void (*fn)(void *), void *arg) {
    if (sync_shaders()) { fn(arg); return; }
    workers_start();
    Job *j = malloc(sizeof *j);
    j->fn = fn; j->arg = arg; j->next = NULL;
    pthread_mutex_lock(&jobs_lock);
    if (pjobs_tail) pjobs_tail->next = j; else pjobs_head = j;
    pjobs_tail = j;
    pthread_cond_signal(&jobs_cond);
    pthread_mutex_unlock(&jobs_lock);
}

// ================================================================== state
typedef struct {
    NvnTexture *color[8];
    NvnTextureView cview[8];
    uint8_t has_cview[8];
    int ncolor;
    NvnTexture *depth;
    NvnTextureView dview;
    uint8_t has_dview;
} RtState;

typedef struct { uint64_t addr, size; } Range;

static struct {
    RtState rt;
    bool rt_dirty;
    NvnProgram *program;
    uint8_t blend[8][8];
    uint32_t channel_mask;
    uint8_t color_state[4], ds[8], ms[0x18], poly[4];
    float poly_offset[3];
    float alpha_ref;  // (SwitchRecomp) nvnCommandBufferSetAlphaRef: the alpha test's reference (color_state[2] its function)
    uint32_t attrib[16];
    int nattrib;
    uint32_t stream[16][2];
    int nstream;
    Range vbuf[16], ubuf[6][18], sbuf[6][16];
    uint64_t tex[6][32], img[6][8];
    NvnDescPool *tpool, *spool;
    float viewport[16][4];
    int32_t scissor[16][4];
    float depth_range[16][2];
    float blend_color[4];
    uint32_t stencil_ref[2], stencil_mask[2], stencil_vmask[2];
    bool prim_restart;
    uint32_t restart_index;
    uint64_t copy_row_stride, copy_image_stride;
} st;

uint32_t nvn_window_origin(void);
uint32_t nvn_depth_mode(void);
bool renderer_origin_lower_left(void) { return nvn_window_origin() == 0; }

static uint64_t cum_build_ns;  // ([hitch] lines) render-thread time waiting for or doing shader / pipeline builds
// (LARECOMP_VK_PROF) called once per presented frame: frames over 50 ms are logged with where their time went.
// present_ns: time in backend_present's acquire/blit/present.
void vk_prof_frame(uint64_t frame, uint64_t present_ns) {
    /* Buffered per-present evidence. Decoder completions run on another thread and
       overlap these costs; queue idle includes waiting for the game and its pacing. */
    static int movie_init;
    static FILE *movie_csv;
    if (!movie_init) {
        movie_init = 1;
        if (getenv("SWR_MOVIE_TIMING")) {
            movie_csv = fopen("movie_frames.csv", "w");
            if (movie_csv) {
                setvbuf(movie_csv, NULL, _IOFBF, 65536);
                fprintf(movie_csv,"frame,now_ns,exec_total_ns,gpu_wait_total_ns,present_ns,queue_idle_total_ns,decode_total_ns,decode_jobs,decode_active\n");
            }
        }
    }
    if (movie_csv) {
        extern void swr_movie_timing(uint64_t*, uint64_t*, uint64_t*);
        extern uint64_t rq_movie_idle_ns(void);
        uint64_t dec, jobs, active;
        swr_movie_timing(&dec, &jobs, &active);
        fprintf(movie_csv,"%llu,%llu,%llu,%llu,%llu,%llu,%llu,%llu,%llu\n",
            (unsigned long long)frame, (unsigned long long)SDL_GetTicksNS(),
            (unsigned long long)cum_exec, (unsigned long long)__atomic_load_n(&cum_wait,__ATOMIC_RELAXED),
            (unsigned long long)present_ns, (unsigned long long)rq_movie_idle_ns(),
            (unsigned long long)dec, (unsigned long long)jobs, (unsigned long long)active);
        if (frame % 120 == 0) fflush(movie_csv);
    }
    if (!prof) return;
    static uint64_t last_t, l_exec, l_wait, l_draws, l_subs, l_up, l_upb, l_build;
    extern uint64_t g_tex_up_cum_ns, g_tex_up_cum_bytes;  // (textures.c upload_texture, always counted)
    uint64_t now = SDL_GetTicksNS();
    if (last_t && now - last_t > 50000000) {
        uint64_t dt = now - last_t, ex = cum_exec - l_exec, wt = cum_wait - l_wait;
        LOG("[hitch] frame %llu: %.0f ms = backend exec %.1f (of which GPU waits %.1f, texture uploads %.1f for %.1f MB, shader builds %.1f) "
            "+ present %.1f + other %.1f; %llu draws, %llu submits, compiles %d pending\n", (unsigned long long)frame, dt / 1e6, ex / 1e6,
            wt / 1e6, (g_tex_up_cum_ns - l_up) / 1e6, (g_tex_up_cum_bytes - l_upb) / 1048576.0, (cum_build_ns - l_build) / 1e6,
            present_ns / 1e6, ((double)dt - ex - present_ns) / 1e6, (unsigned long long)(cum_draws - l_draws),
            (unsigned long long)(cum_submits - l_subs), atomic_load(&stat_compiles));
    }
    {   // SwitchRecomp: the same frame's render-thread parts (the 2 s stats reset these totals: a smaller value than
        // last time means a reset, and the value is this frame's own). Runs of ~85 ms frames with ~2100 draws, no GPU
        // waits nor uploads, came back in fights (11 FPS on the counter): which part grows?
        enum { P_DRAW, P_PRE, P_KEY, P_SETS, P_CB, P_WR, P_TEX, P_VTX, P_DISP, P_DSNAP, P_DGF, P_DSET, P_PASS, P_N };
        uint64_t cur[P_N] = {prof_draw, prof_pre, prof_key, prof_sets, prof_sets_cb, prof_sets_up, prof_tex, prof_vtx,
                             prof_disp, prof_disp_snap, prof_disp_gf, prof_disp_set, prof_pass};
        static uint64_t last[P_N];
        static uint64_t l_disp_n;
        uint64_t d[P_N];
        for (int i = 0; i < P_N; i++) { d[i] = cur[i] >= last[i] ? cur[i] - last[i] : cur[i]; last[i] = cur[i]; }
        uint64_t dn = stat_dispatches >= l_disp_n ? stat_dispatches - l_disp_n : stat_dispatches;
        l_disp_n = stat_dispatches;
        if (last_t && now - last_t > 50000000)
            LOG("[hitch]   parts: draw %.1f (pre %.1f key %.1f sets %.1f [cbuf %.1f write %.1f] tex %.1f vtx %.1f) dispatch %.1f "
                "(snap %.1f gfast %.1f set %.1f; %llu dispatches) begin pass %.1f ms\n",
                d[P_DRAW] / 1e6, d[P_PRE] / 1e6, d[P_KEY] / 1e6, d[P_SETS] / 1e6, d[P_CB] / 1e6, d[P_WR] / 1e6, d[P_TEX] / 1e6,
                d[P_VTX] / 1e6, d[P_DISP] / 1e6, d[P_DSNAP] / 1e6, d[P_DGF] / 1e6, d[P_DSET] / 1e6, (unsigned long long)dn,
                d[P_PASS] / 1e6);
    }
    last_t = now; l_exec = cum_exec; l_wait = cum_wait; l_draws = cum_draws; l_subs = cum_submits;
    l_up = g_tex_up_cum_ns; l_upb = g_tex_up_cum_bytes; l_build = cum_build_ns;
}

// (the slow-frame log, slowframe.h; the game thread) running totals this file keeps anyway
void renderer_slow_counters(uint64_t *submits, uint64_t *gpu_wait_ns, uint64_t *imports) {
    *submits = __atomic_load_n(&cum_submits, __ATOMIC_RELAXED);
    *gpu_wait_ns = __atomic_load_n(&cum_wait, __ATOMIC_RELAXED);
    *imports = (uint64_t)__atomic_load_n(&gc_imported, __ATOMIC_RELAXED);
}

// LARECOMP_LOG_SKIPS=1: the skipped draws and dispatches of each stats interval by reason, and the top offenders
// (shader code addresses and content hashes, as in "[shader] slow build" / shader_variants.txt, and how long they
// have been skipped without a break). "building" for tens of seconds is a build that never finishes.
enum { SK_NO_PROGRAM, SK_NO_STAGES, SK_PROG_BUILDING, SK_PROG_FAILED, SK_PIPE_BUILDING, SK_PIPE_FAILED, SK_CS_BUILDING,
       SK_CS_FAILED, SK_TOPOLOGY, SK_DEBUG_SKIP, SK_HIDDEN, SK_N };
static const char *const skip_names[SK_N] = {
    "no program", "program missing a stage", "program building", "program failed", "pipeline building", "pipeline failed",
    "compute building", "compute failed", "topology", "debug skip list", "hidden on purpose"};
// SwitchRecomp: nvnCommandBufferBindProgram binds per stage. MUA3 keeps each stage in its own NVNprogram, while the
// executor below reads every stage from st.program, so the bound stages are composed into one (render thread only).
static NvnProgram *las_compose(NvnProgram *np, uint32_t mask) {
    enum { COMP_N = 8192 };
    static NvnProgram *bound[6];
    static struct { NvnProgram *key[6]; NvnProgram *comp; } tab[COMP_N];
    if (!mask) mask = np ? np->stage_mask : 0;
    for (int i = 0; i < 6; i++)
        if (mask & (1u << i)) bound[i] = np && (np->stage_mask & (1u << i)) ? np : NULL;
    uint64_t h = 0xcbf29ce484222325ull;
    for (int i = 0; i < 6; i++) { h ^= (uint64_t)(uintptr_t)bound[i]; h *= 0x100000001B3ull; }
    uint32_t j = (uint32_t)(h ^ (h >> 29)) & (COMP_N - 1);
    while (tab[j].comp && memcmp(tab[j].key, bound, sizeof bound)) j = (j + 1) & (COMP_N - 1);
    if (!tab[j].comp) {
        memcpy(tab[j].key, bound, sizeof bound);
        tab[j].comp = calloc(1, sizeof(NvnProgram));
    }
    NvnProgram *c = tab[j].comp;
    c->stage_mask = 0;
    for (int i = 0; i < 6; i++) {
        if (bound[i]) {
            if (c->stages[i].code_addr != bound[i]->stages[i].code_addr) c->stages[i] = bound[i]->stages[i];
            c->stage_mask |= 1u << i;
        } else memset(&c->stages[i], 0, sizeof c->stages[i]);
    }
    return c;
}
static int log_skips = -1;  // (-1: not read yet: the first skip reads it)
static uint64_t skip_n[SK_N];
#define SKIP_TOP 32
static struct { int why; uint64_t a, b, ha, hb, n, first_ns; } skip_top[SKIP_TOP];
static int skip_ntop;
static void skip_note(int why, bool compute) {
    if (log_skips < 0) log_skips = getenv("LARECOMP_LOG_SKIPS") && atoi(getenv("LARECOMP_LOG_SKIPS")) != 0;
    if (!log_skips) return;
    skip_n[why]++;
    const NvnProgram *p = st.program;
    uint64_t a = p ? p->stages[compute ? 5 : 0].code_addr : 0, b = p && !compute ? p->stages[1].code_addr : 0;
    int j = 0;
    while (j < skip_ntop && !(skip_top[j].why == why && skip_top[j].a == a && skip_top[j].b == b)) j++;
    if (j == skip_ntop) {
        if (skip_ntop < SKIP_TOP) skip_ntop++;
        else {  // (full: the entry skipped least this interval goes)
            j = 0;
            for (int i = 1; i < SKIP_TOP; i++) if (skip_top[i].n < skip_top[j].n) j = i;
        }
        skip_top[j].why = why; skip_top[j].a = a; skip_top[j].b = b; skip_top[j].n = 0;
        skip_top[j].ha = p ? shader_stage_hash(&p->stages[compute ? 5 : 0]) : 0;
        skip_top[j].hb = p && !compute ? shader_stage_hash(&p->stages[1]) : 0;
        skip_top[j].first_ns = SDL_GetTicksNS();
    }
    skip_top[j].n++;
}
#define SKIP(why) do { stat_skipped++; if (log_skips) skip_note(why, false); } while (0)
#define SKIP_CS(why) do { stat_skipped++; if (log_skips) skip_note(why, true); } while (0)
static void skip_log(void) {
    if (log_skips <= 0) return;
    uint64_t total = 0;
    for (int i = 0; i < SK_N; i++) total += skip_n[i];
    if (total) {
        LOG("[skips] %llu:", (unsigned long long)total);
        for (int i = 0; i < SK_N; i++) if (skip_n[i]) LOG(" %s %llu", skip_names[i], (unsigned long long)skip_n[i]);
        uint64_t now = SDL_GetTicksNS();
        bool shown[SKIP_TOP] = {0};
        for (int t = 0; t < 4; t++) {  // the top offenders of this interval
            int best = -1;
            for (int i = 0; i < skip_ntop; i++)
                if (skip_top[i].n && !shown[i] && (best < 0 || skip_top[i].n > skip_top[best].n)) best = i;
            if (best < 0) break;
            shown[best] = true;
            bool cs = skip_top[best].why == SK_CS_BUILDING || skip_top[best].why == SK_CS_FAILED;
            LOG("%s %s: %s %llx (%016llx)", t ? "," : " | top", skip_names[skip_top[best].why], cs ? "cs" : "vs",
                (unsigned long long)skip_top[best].a, (unsigned long long)skip_top[best].ha);
            if (!cs) LOG(" fs %llx (%016llx)", (unsigned long long)skip_top[best].b, (unsigned long long)skip_top[best].hb);
            LOG(" x%llu, for %llu s", (unsigned long long)skip_top[best].n,
                (unsigned long long)((now - skip_top[best].first_ns) / 1000000000ull));
        }
        LOG("\n");
    }
    memset(skip_n, 0, sizeof skip_n);
    int k = 0;  // (an offender not skipped this interval is dropped: its "for N s" starts again if it comes back)
    for (int i = 0; i < skip_ntop; i++)
        if (skip_top[i].n) { skip_top[k] = skip_top[i]; skip_top[k++].n = 0; }
    skip_ntop = k;
}

// Builds in flight (programs, graphics / compute pipelines): one still running after 10 s is logged once, with its
// shaders' code addresses. "[shader] slow build" only comes when a build finishes, so one that never does (its draws
// or dispatches skipped for good, compile 0 in the stats) left no trace.
#define BUILDS_MAX 64
static pthread_mutex_t builds_lock = PTHREAD_MUTEX_INITIALIZER;
static struct { const char *what; uint64_t c0, c1, t0; bool logged; } builds[BUILDS_MAX];
static int build_begin(const char *what, uint64_t c0, uint64_t c1) {
    pthread_mutex_lock(&builds_lock);
    int s = 0;
    while (s < BUILDS_MAX && builds[s].what) s++;
    if (s < BUILDS_MAX) { builds[s].what = what; builds[s].c0 = c0; builds[s].c1 = c1; builds[s].t0 = SDL_GetTicksNS(); builds[s].logged = false; }
    pthread_mutex_unlock(&builds_lock);
    return s < BUILDS_MAX ? s : -1;
}
static void build_end(int s) {
    if (s < 0) return;
    pthread_mutex_lock(&builds_lock);
    builds[s].what = NULL;
    pthread_mutex_unlock(&builds_lock);
}
static void builds_check(void) {
    uint64_t now = SDL_GetTicksNS();
    pthread_mutex_lock(&builds_lock);
    for (int s = 0; s < BUILDS_MAX; s++) {
        if (!builds[s].what || builds[s].logged || now - builds[s].t0 < 10000000000ull) continue;
        builds[s].logged = true;
        LOG("[shader] still building after %llu s: %s %llx %llx\n", (unsigned long long)((now - builds[s].t0) / 1000000000ull),
            builds[s].what, (unsigned long long)builds[s].c0, (unsigned long long)builds[s].c1);
    }
    pthread_mutex_unlock(&builds_lock);
}

const char *renderer_stats(void) {
    skip_log();
    builds_check();
    static int dumps;
    if (dumps++ < 3) {
        LOG("[vk] command counts:");
        for (int i = 0; i < CMD_COUNT; i++) if (op_counts[i]) LOG(" %d:%llu", i, (unsigned long long)op_counts[i]);
        LOG("\n");
    }
    snprintf(stats_text, sizeof stats_text,
             "%llu draws, %llu skipped, %llu passes, %llu dispatches, %llu flushes, wait %.0fms, compile %d, fbcopy %llu, upload %.1fMB, "
             "deferred %llu, snap %lluKB/%llu",
             (unsigned long long)stat_draws, (unsigned long long)stat_skipped, (unsigned long long)stat_passes,
             (unsigned long long)stat_dispatches, (unsigned long long)stat_flushes,
             (double)__atomic_exchange_n(&stat_wait_ns, 0, __ATOMIC_RELAXED) / 1e6,
             atomic_exchange(&stat_compiles, 0), (unsigned long long)stat_feedback_copies, (double)stat_upload_bytes / 1048576.0,
             (unsigned long long)__atomic_exchange_n(&stat_deferred, 0, __ATOMIC_RELAXED), (unsigned long long)(stat_snap_bytes >> 10),
             (unsigned long long)stat_snap_copies);  // (overlap: SyncWaits returned early; storage copies made)
    stat_feedback_copies = stat_upload_bytes = stat_snap_bytes = stat_snap_copies = 0;
    if (stat_gres[GRS_DISP]) {  // (gfast resident) see stat_gres
        size_t n = strlen(stats_text);
        snprintf(stats_text + n, sizeof stats_text - n,
                 ", gfres %llu disp %llu reuse %llu new, fl %llu cmd %llu ovl %llu full %llu heap, in %lluKB back %lluKB",
                 (unsigned long long)stat_gres[GRS_DISP], (unsigned long long)stat_gres[GRS_REUSE], (unsigned long long)stat_gres[GRS_NEW],
                 (unsigned long long)stat_gres[GRS_FL_CMD], (unsigned long long)stat_gres[GRS_FL_OVERLAP],
                 (unsigned long long)stat_gres[GRS_FL_FULL], (unsigned long long)stat_gres[GRS_FL_HEAP],
                 (unsigned long long)(stat_gres[GRS_IN] >> 10), (unsigned long long)(stat_gres[GRS_BACK] >> 10));
        n = strlen(stats_text);
        snprintf(stats_text + n, sizeof stats_text - n, ", keep %llu hit %lluKB in %llu draws %llu new %llu dropped %lluKB not back %llu warn",
                 (unsigned long long)stat_gres[GRS_KEEP_HIT], (unsigned long long)(stat_gres[GRS_KEEP_IN] >> 10),
                 (unsigned long long)stat_gres[GRS_KEEP_DRAW], (unsigned long long)stat_gres[GRS_KEEP_NEW],
                 (unsigned long long)stat_gres[GRS_KEEP_DROP], (unsigned long long)(stat_gres[GRS_KEEP_SKIP] >> 10),
                 (unsigned long long)stat_gres[GRS_KEEP_WARN]);
        memset(stat_gres, 0, sizeof stat_gres);
    }
    {
        extern void vk_alias_stats(void);
        vk_alias_stats();
    }
    if (prof) {
        prof_up = prof_up_ns;
        prof_up_ns = 0;
        RecStats rs;  // (the recorder's counters for this interval: record.c)
        rec_stats_take(&rs);
        prof_submit = rs.submit_ns;
        size_t n = strlen(stats_text);
        snprintf(stats_text + n, sizeof stats_text - n, " | gpu %.0f cpu exec %.0f draw %.0f (pre %.0f key %.0f dyn %.0f sets %.0f tex %.0f (upload %.0f) vtx %.0f) submit %.0f ms",
                 prof_gpu / 1e6, prof_exec / 1e6, prof_draw / 1e6, prof_pre / 1e6, prof_key / 1e6, prof_dyn / 1e6, prof_sets / 1e6,
                 prof_tex / 1e6, prof_up / 1e6, prof_vtx / 1e6, prof_submit / 1e6);
        extern uint64_t prof_tex_checks, prof_tex_samples, prof_tex_full, prof_tex_full_bytes, prof_tex_dyn;
        extern uint64_t prof_tex_partial, prof_tex_partial_bytes;
        n = strlen(stats_text);
        snprintf(stats_text + n, sizeof stats_text - n, " | tex checks %llu samples %llu full %llu (%.1f MB, dynamic %llu) partial %llu (%.1f MB)",
                 (unsigned long long)prof_tex_checks, (unsigned long long)prof_tex_samples, (unsigned long long)prof_tex_full,
                 prof_tex_full_bytes / 1048576.0, (unsigned long long)prof_tex_dyn,
                 (unsigned long long)prof_tex_partial, prof_tex_partial_bytes / 1048576.0);
        n = strlen(stats_text);
        snprintf(stats_text + n, sizeof stats_text - n, " | pass ends:");
        for (int l = 0; l < 4096; l++)
            if (prof_end_line[l] > 20) { n = strlen(stats_text); snprintf(stats_text + n, sizeof stats_text - n, " %d:%u", l, prof_end_line[l]); }
        memset(prof_end_line, 0, sizeof prof_end_line);
        n = strlen(stats_text);
        if (gc_shift) {
            snprintf(stats_text + n, sizeof stats_text - n, " | heap chunks %d imported (%llu MB), %llu misses", gc_imported,
                     (unsigned long long)gc_imported_bytes >> 20, (unsigned long long)stat_gc_misses);
            n = strlen(stats_text);
            if (gc_lazy) {
                snprintf(stats_text + n, sizeof stats_text - n, ", pointer scans %llu (%.2f MB), %llu skipped",
                         (unsigned long long)prof_scan_calls, prof_scan_bytes / 1048576.0, (unsigned long long)prof_scan_skipped);
                n = strlen(stats_text);
            }
            prof_scan_calls = prof_scan_bytes = prof_scan_skipped = 0;
        }
        snprintf(stats_text + n, sizeof stats_text - n, " | views created %llu | counters gpu %llu | pace %s, %llu frames over", (unsigned long long)prof_views_created,
                 (unsigned long long)stat_counters_gpu, pace_is_slow() ? "30" : "60", (unsigned long long)pace_frames_over());
        stat_counters_gpu = 0;
        {
            extern uint64_t prof_vc_hits, prof_vc_bypass, prof_vc_copied, prof_vc_queries, prof_vc_scan_pages, prof_vc_scan_ns;
            n = strlen(stats_text);
            snprintf(stats_text + n, sizeof stats_text - n,  " | vcache %llu hit %llu in place %.1f MB copied, %llu queries %.2f ms, %llu pages written",
                     (unsigned long long)prof_vc_hits, (unsigned long long)prof_vc_bypass, prof_vc_copied / 1048576.0,
                     (unsigned long long)prof_vc_queries, prof_vc_scan_ns / 1e6, (unsigned long long)prof_vc_scan_pages);
            prof_vc_hits = prof_vc_bypass = prof_vc_copied = prof_vc_queries = prof_vc_scan_pages = prof_vc_scan_ns = 0;
            extern uint64_t prof_tex_watch_skips;
            n = strlen(stats_text);
            snprintf(stats_text + n, sizeof stats_text - n, " | tex unwritten %llu", (unsigned long long)prof_tex_watch_skips);
            prof_tex_watch_skips = 0;
            n = strlen(stats_text);
            snprintf(stats_text + n, sizeof stats_text - n, " | const blocks %s: %llu reused %llu copied", cbuf_lean() ? "lean" : "full",
                     (unsigned long long)prof_cb_reused, (unsigned long long)prof_cb_copied);
            prof_cb_reused = prof_cb_copied = 0;
            n = strlen(stats_text);
            snprintf(stats_text + n, sizeof stats_text - n, " | hook pass %llu draws, %llu with known textures",
                     (unsigned long long)prof_hook_draws, (unsigned long long)prof_hook_known);
            prof_hook_draws = prof_hook_known = 0;
            n = strlen(stats_text);
            snprintf(stats_text + n, sizeof stats_text - n, " | key memo %s: program %llu pipeline %llu of %llu", key_memo_on() ? "on" : "off",
                     (unsigned long long)prof_prog_memo, (unsigned long long)prof_pipe_memo, (unsigned long long)prof_key_draws);
            prof_prog_memo = prof_pipe_memo = prof_key_draws = 0;
            n = strlen(stats_text);
            snprintf(stats_text + n, sizeof stats_text - n, " | sets (reuse %s, batch %s, recycle %s): %llu reused %llu written, %llu allocated"
                     " (%llu new from the pools in %llu calls), pool resets %llu %.2f ms%s",
                     set_reuse_on() ? "on" : "off", rec_set_batch() ? "on" : "off", rec_set_recycle() ? "on" : "off",
                     (unsigned long long)prof_sets_reused, (unsigned long long)prof_sets_new, (unsigned long long)rs.set_allocs,
                     (unsigned long long)rs.sets_fresh, (unsigned long long)rs.set_calls, (unsigned long long)rs.pool_resets,
                     rs.pool_reset_ns / 1e6, rec_on() ? " (on the recorder)" : "");
            prof_sets_reused = prof_sets_new = 0;
            n = strlen(stats_text);
            snprintf(stats_text + n, sizeof stats_text - n, " | sets parts: cbuf %.0f tex %.0f alloc %.0f write %.0f ms | compute overlap %llu, barriers %llu | clears folded %llu"
                     " | dispatch cpu %.0f ms (program %.0f snap %.0f gfast %.0f set %.0f) | begin pass %.0f ms",
                     prof_sets_cb / 1e6, prof_sets_tx / 1e6, prof_sets_al / 1e6, prof_sets_up / 1e6,
                     (unsigned long long)stat_cs_overlap, (unsigned long long)stat_cs_barrier, (unsigned long long)stat_clear_folded,
                     prof_disp / 1e6, prof_disp_prog / 1e6, prof_disp_snap / 1e6, prof_disp_gf / 1e6, prof_disp_set / 1e6, prof_pass / 1e6);
            stat_cs_overlap = stat_cs_barrier = stat_clear_folded = 0;
            prof_disp = prof_disp_prog = prof_disp_snap = prof_disp_gf = prof_disp_set = prof_pass = 0;
            prof_sets_cb = prof_sets_tx = prof_sets_al = prof_sets_up = 0;
            n = strlen(stats_text);
            snprintf(stats_text + n, sizeof stats_text - n, " | slot wait %.1f ms", prof_slot_wait / 1e6);
            prof_slot_wait = 0;
            n = strlen(stats_text);
            // the recorder thread (record.c): packets queued, the translating thread's time queuing them, the recorder's
            // time making the calls, and the waits on it (drain: ImGui / idle waits; seq: GPU waits that had to wait for a
            // submission to be handed to the driver first; present: the next frame's acquire waiting for the last present;
            // full: the ring full)
            snprintf(stats_text + n, sizeof stats_text - n, " | recorder %s: %llu packets (%.1f MB) enqueue %.1f ms, busy %.1f ms (%llu wakes), waits:"
                     " drain %llux %.1f ms, seq %llux %.1f ms, present %llux %.1f ms, full %llux %.1f ms, pipes %llux %.1f ms, dropped %llu",
                     rec_on() ? "on" : "off", (unsigned long long)rs.packets, rs.bytes / 1048576.0, rs.enqueue_ns / 1e6, rs.busy_ns / 1e6,
                     (unsigned long long)rs.wakeups, (unsigned long long)rs.drains, rs.drain_ns / 1e6, (unsigned long long)rs.seq_waits,
                     rs.seq_wait_ns / 1e6, (unsigned long long)rs.present_waits, rs.present_wait_ns / 1e6, (unsigned long long)rs.full_waits,
                     rs.full_ns / 1e6, (unsigned long long)rs.pipe_waits, rs.pipe_wait_ns / 1e6, (unsigned long long)rs.draws_dropped);
        }
        {   // GPU time per frame by part (see gpu_timer_add), CPU waits per frame by place (device.c g_vk_frame_waits)
            static uint64_t lw[4];
            uint64_t dw[4];
            for (int i = 0; i < 4; i++) {  // ([2], [3]: the recorder's)
                uint64_t v = __atomic_load_n(&g_vk_frame_waits[i], __ATOMIC_RELAXED);
                dw[i] = v - lw[i], lw[i] = v;
            }
            double nf = prof_wframes ? (double)prof_wframes : 1, np = dw[3] ? (double)dw[3] : 1;
            double gap = ((double)prof_span - (double)prof_gpu - (double)prof_win) / nf / 1e6;
            n = strlen(stats_text);
            snprintf(stats_text + n, sizeof stats_text - n, " | gpu/frame game %.1f window %.1f span %.1f gap %.1f ms (%llu frames)"
                     " | cpu wait/frame slot %.1f acquire %.1f present %.1f ms",
                     prof_gpu / nf / 1e6, prof_win / nf / 1e6, prof_span / nf / 1e6, prof_wframes ? gap : 0.0,
                     (unsigned long long)prof_wframes, dw[0] / np / 1e6, dw[1] / np / 1e6, dw[2] / np / 1e6);
            n = strlen(stats_text);
            snprintf(stats_text + n, sizeof stats_text - n, " | gpu outside spans/frame: between frames %.2f, idle in frame %.2f, uploads %.2f ms (%llu), rewaits %llu, depth read in place %llu (%llu breaks)",
                     prof_between / nf / 1e6, prof_idle / nf / 1e6, prof_upl / nf / 1e6, (unsigned long long)prof_upl_n,
                     (unsigned long long)__atomic_exchange_n(&stat_rewaits, 0, __ATOMIC_RELAXED),
                     (unsigned long long)stat_depth_inplace, (unsigned long long)stat_depth_inplace_breaks);
            stat_depth_inplace = stat_depth_inplace_breaks = 0;
            prof_win = prof_span = prof_wframes = 0;
            prof_between = prof_idle = prof_upl = prof_upl_n = 0;
        }
        pthread_mutex_lock(&wait_tab_lock);
        for (int i = 0; i < 12 && wait_tab[i].why; i++) {
            n = strlen(stats_text);
            snprintf(stats_text + n, sizeof stats_text - n, "%s%s %llux %.0f ms", i ? "," : " | waits:", wait_tab[i].why,
                     (unsigned long long)wait_tab[i].n, wait_tab[i].ns / 1e6);
            if (wait_tab[i].recorder_n) {
                n = strlen(stats_text);
                snprintf(stats_text + n, sizeof stats_text - n, " (recorder %llux %.1f ms)",
                         (unsigned long long)wait_tab[i].recorder_n, wait_tab[i].recorder_ns / 1e6);
            }
        }
        memset(wait_tab, 0, sizeof wait_tab);
        pthread_mutex_unlock(&wait_tab_lock);
        prof_views_created = 0;
        prof_tex_checks = prof_tex_samples = prof_tex_full = prof_tex_full_bytes = prof_tex_dyn = 0;
        prof_tex_partial = prof_tex_partial_bytes = 0;
        prof_exec = prof_draw = prof_sets = prof_vtx = prof_submit = prof_pre = prof_key = prof_dyn = prof_tex = prof_up = prof_gpu = 0;
    }
    stat_draws = stat_skipped = stat_passes = stat_dispatches = stat_flushes = 0;
    return stats_text;
}

static void st_defaults(void) {
    memset(&st, 0, sizeof st);
    for (int i = 0; i < 16; i++) {
        st.viewport[i][2] = 1280; st.viewport[i][3] = 720;
        st.scissor[i][2] = 16384; st.scissor[i][3] = 16384;
        st.depth_range[i][1] = 1.0f;
    }
    st.channel_mask = 0xFFFFFFFF;
    st.stencil_mask[0] = st.stencil_mask[1] = 0xFF;
    st.stencil_vmask[0] = st.stencil_vmask[1] = 0xFF;
    st.ds[1] = 1; st.ds[2] = 2;
    st.poly[1] = 1; st.poly[2] = 2;
    for (int i = 0; i < 8; i++) { st.blend[i][1] = 2; st.blend[i][2] = 1; st.blend[i][3] = 2; st.blend[i][4] = 1; st.blend[i][5] = 1; st.blend[i][6] = 1; }
}

static VkPipeline pipe_resolve(void *obj, bool wait);
void vk_exec_init(void) {
    prof = getenv("LARECOMP_VK_PROF") != NULL;
    if (prof) prof_up_ns = 0;
    // the GPU timer (LARECOMP_VK_GPU_TIMER=0: off - dynamic resolution then goes by the frame times)
    const char *gt = getenv("LARECOMP_VK_GPU_TIMER");
    if (g_vk.ts_bits && g_vk.props.limits.timestampComputeAndGraphics && g_vk.props.limits.timestampPeriod > 0 && !(gt && !atoi(gt))) {
        VkQueryPoolCreateInfo qi = {.sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO, .queryType = VK_QUERY_TYPE_TIMESTAMP, .queryCount = SUBS * 5};
        if (vkCreateQueryPool(g_vk.dev, &qi, NULL, &prof_qp) != VK_SUCCESS) prof_qp = VK_NULL_HANDLE;
    }
    gpu_timer_on = prof_qp != VK_NULL_HANDLE;
    LOG("[vk] GPU timer %s (dynamic resolution goes by %s)\n", gpu_timer_on ? "on" : "off", gpu_timer_on ? "GPU time" : "frame times");
    st_defaults();
    // The heap's chunk / lazy decision now, on this thread, before the render thread and the build workers exist:
    // they read gc_shift / gc_lazy directly (a buffer copy can come before any shader was translated)
    gmem_chunk_shift();
    // The command buffers of every slot, from the pool, before the recorder thread exists: from then on the pool and
    // the buffers are the recorder's (begun, recorded, ended and submitted in packet order)
    for (int i = 0; i < SUBS; i++) {
        VkCommandBuffer cbs[2];
        VkCommandBufferAllocateInfo ai = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, .commandPool = g_vk.pool,
                                          .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 2};
        VK_CHECK(vkAllocateCommandBuffers(g_vk.dev, &ai, cbs));
        subs[i].main = cbs[0];
        subs[i].upload = cbs[1];
    }
    rec_set_pipe_resolver(pipe_resolve);
    rec_init(prof != 0);
}

void renderer_texture_scale(NvnTexture *t, float *sx, float *sy);
void renderer_texture_fraction(NvnTexture *t, float *fx, float *fy);  // (textures.c: the part the contents occupy)
bool renderer_texture_presented(NvnTexture *t);
bool renderer_texture_first_write(NvnTexture *t);
bool renderer_texture_level_fresh(NvnTexture *t);
bool renderer_texture_frame_fresh(NvnTexture *t);
void renderer_texture_mark_presented(NvnTexture *t);
uint64_t renderer_present_count(void);
void renderer_save_texture_tex(TexBackend *b, const char *path);
static float pass_sx = 1, pass_sy = 1;
static float vp_sx = 1, vp_sy = 1, vp_ox = 0, vp_oy = 0;
static float tex_sc[2][64][2];
static float tex_fr[2][64][2];  // per bound texture slot: the part of the texture the contents occupy (Dynamic)
static uint32_t tex_wh[2][64][2];

// ================================================================== render passes
static VkFormat pass_color[8], pass_depth, pass_stencil;
static uint32_t pass_ncolor, pass_samples = 1, pass_w, pass_h;
static int debug_pass_no;

// A draw's vertex layout. Without dynamic vertex input it is copied into the PipeKey (each layout its own pipeline);
// with it (g_vk.vids) the key leaves it out and draw_ sets it (vkCmdSetVertexInputEXT) when it changes.
typedef struct {
    uint32_t attr_mask, used_streams;
    uint32_t attr_fmt[32], attr_off[32], attr_bind[32];
    uint32_t stride[17], divisor[17];  // divisor 0: per vertex; else per instance
} VtxLayout;

// Redundant-state filter: what draw() last set in the current command buffer, so unchanged pipeline binds, dynamic
// state and vertex / index buffer binds are not recorded again (a draw used to issue ~20 vkCmd* calls; most repeat the
// previous draw's). Forgotten (ss_forget) whenever something else may have recorded state: a new command buffer, a new
// render pass (present, ImGui, post-processing and copies all run between game passes) and the clear pipeline.
// Descriptor sets are always bound (sharing identical sets within a submission was tried: a third matched, but
// comparing them cost more than allocating and writing them on NVIDIA; with dynamic uniform buffers most sets repeat
// their program's previous one, which stage_set keeps: "set reuse").
// LARECOMP_VK_STATE_FILTER=0: every draw sets everything, as before.
enum { SS_PIPE = 1 << 0, SS_DT = 1 << 1, SS_DW = 1 << 2, SS_DOP = 1 << 3, SS_STEN = 1 << 4, SS_SFACE0 = 1 << 5, SS_SFACE1 = 1 << 6,
       SS_BC = 1 << 7, SS_CULL = 1 << 8, SS_FF = 1 << 9, SS_TOPO = 1 << 10, SS_PRE = 1 << 11, SS_DBE = 1 << 12, SS_DB = 1 << 13,
       SS_VP = 1 << 14, SS_SC = 1 << 15, SS_IB = 1 << 16, SS_VI = 1 << 17 };
static struct {
    uint32_t known;  // SS_* bits: the value below is what the command buffer has
    uint32_t vb_known;  // per vertex binding
    const void *pipe;   // the Pipe bound (a building one has no handle yet: WAIT_PIPES)
    VkBool32 dt, dw, sten, pre, dbe;
    VkCompareOp dop;
    uint32_t sface[2][7];  // fail, pass, depth fail, compare, compare mask, write mask, reference
    float bc[4], db[3];
    VkCullModeFlags cull;
    VkFrontFace ff;
    VkPrimitiveTopology topo;
    VkViewport vp;
    VkRect2D sc;
    VkBuffer ib; VkDeviceSize io; VkIndexType it;
    VkBuffer vb[17]; VkDeviceSize vo[17];
    VtxLayout vi;  // (dynamic vertex input)
} ss;
static int ss_on = -1;
static void ss_forget(void) { ss.known = 0; ss.vb_known = 0; }
static bool ss_enabled(void) {
    if (ss_on < 0) { const char *e = getenv("LARECOMP_VK_STATE_FILTER"); ss_on = !e || atoi(e) != 0; }
    return ss_on;
}
// true: the state must be recorded (and is remembered as known)
static inline bool ss_need(uint32_t bit, bool same) {
    if (ss_on && (ss.known & bit) && same) return false;
    ss.known |= bit;
    return true;
}

// SwitchRecomp: clears folded into the pass's start. MUA3 clears its targets (the 5-target scene pass at 4K: ~166 MB)
// right after binding them; each pass began with LOAD - every byte read back - and then ClearAttachments wrote it all
// again. A whole-target clear before the pass has begun is kept pending instead and the pass begins with loadOp CLEAR.
// Anything that ends the pass or changes the targets first begins and ends the pass, so a pending clear is never lost.
// SWR_LAS_CLEAR_FOLD=1: on. OFF by default (2026-11-17): with it, the first resolution change in PC Settings crashed
// inside the NVIDIA driver (access 0x130 on the render thread) even with pending clears applied before any other
// command and held through begin_pass; with it off, seven changes in a row were fine. Cause not found yet.
static uint8_t pend_cmask;
static VkClearColorValue pend_cval[8];
static bool pend_d, pend_s;
static float pend_dval;
static uint32_t pend_sval;
static int pend_hold;
static bool clear_fold_on(void) {
    static int v = -1;
    if (v < 0) { const char *e = getenv("SWR_LAS_CLEAR_FOLD"); v = e && atoi(e) != 0; }
    return v;
}
static inline bool pend_any(void) { return pend_cmask || pend_d || pend_s; }
static void begin_pass(void);
static void vk_end_pass_real(int line);
static void vk_end_pass_at(int line) {
    vk_end_pass_real(line);
    if (pend_any() && !pend_hold) {  // (the pending clears happen now: a pass that begins with them, ended at once)
        pend_hold++;
        st.rt_dirty = true;
        begin_pass();
        pend_hold--;
        pend_cmask = 0; pend_d = pend_s = false;  // (taken, or nothing to clear)
        vk_end_pass_real(line);
    }
}
void vk_end_pass(void) { vk_end_pass_at(0); }
#define vk_end_pass() vk_end_pass_at(__LINE__)
static void vk_end_pass_real(int line) {
    if (!in_pass) return;
    depth_read_safe = NULL;
    if (prof && line < 4096) prof_end_line[line]++;
    rec_CmdEndRendering(vk_cmd());
    in_pass = false;
    if (g_debug_frame && st.rt.ncolor && st.rt.color[0] && st.rt.color[0]->backend) {
        char path[256];
        static uint64_t debug_pass_frame = ~0ull;
        static int multi = -1;
        if (multi < 0) multi = getenv("LARECOMP_DEBUG_FRAMES") != NULL;
        if (multi && renderer_present_count() != debug_pass_frame) { debug_pass_frame = renderer_present_count(); debug_pass_no = 0; }
        if (multi) snprintf(path, sizeof path, "build/pass_%llu_%03d.png", (unsigned long long)debug_pass_frame, debug_pass_no++);
        else snprintf(path, sizeof path, "build/pass_%03d.png", debug_pass_no++);
        renderer_save_texture_tex(st.rt.color[0]->backend, path);
    }
}

static uint32_t level_extent(uint32_t v, uint32_t lv) { v >>= lv; return v ? v : 1; }
// The part of a level extent `e` a scalable image's contents occupy (Dynamic resolution: drawn at scale `sc` into an
// image allocated at scale `al`, the top-left part); the whole extent otherwise.
static int content_extent(int e, bool scalable, float sc, float al) {
    if (!scalable || sc == al || al <= 0) return e;
    int c = (int)lroundf(e * sc / al);
    return c < 1 ? 1 : c > e ? e : c;
}

static bool heap_whole_userptr(void);
static void begin_pass(void) {
    if (in_pass && !st.rt_dirty) return;
    uint64_t bp0 = prof ? SDL_GetTicksNS() : 0;
    // (this pass takes the pending clears: nothing until it begins may apply them - ending the previous pass, nor a
    // target remade at a new resolution while its view is made below, whose own vk_end_pass began a pass inside this
    // one's setup: the driver crashed at a resolution change)
    pend_hold++;
    vk_end_pass();
    if (dl_on == 2) renderer_flush();  // (LARECOMP_VK_DEVLOST_TRACE=2: each pass its own submission)
    else {
        // Submit the frame in chunks (as Metal, renderer.m begin_pass): the game puts a whole frame in one command
        // list and waits for its fence early in the next frame, so with one submission per list the GPU sat idle
        // while the list was translated, and the game's wait covered translation + GPU time - with the render thread
        // the translation left the game thread but came back as that wait. LARECOMP_CHUNK_PASSES=<n>: a submission
        // every n render passes (0 = one per list). Default 8 with the render thread (RTX 3080 Ti + i9, Field_11C:
        // gpu wait 0.6 -> 0.25 ms, game thread busy 3.4-3.5 ms vs 4.9 without the render thread); without it,
        // off (chunks cost that thread 0.1-0.3 ms there). Also off by default while the whole heap is one userptr
        // import (heap_whole_userptr): amdgpu checks all of its pages again on every submission, ~5 ms each for the
        // 3.2 GB heap, so ten chunks a frame cost ~50 ms (issue #92: RX 6800 XT, 12 fps at the title screen, where
        // 0c26936 - one submission per list - got 29-41).
        static int chunk = -1;
        static bool chunk_env;
        if (chunk < 0) {
            extern bool rq_on(void);
            const char *e = getenv("LARECOMP_CHUNK_PASSES");
            chunk_env = e != NULL;
            chunk = e ? atoi(e) : rq_on() ? 8 : 0;
        }
        int c = chunk;
        if (c > 0 && !chunk_env && heap_whole_userptr()) {  // (decided at boot: asked here, not cached before it)
            static bool logged;
            if (!logged) { logged = true; LOG("[vk] submission chunks off: the guest heap is one userptr import (AMD)\n"); }
            c = 0;
        }
        if (c > 0 && ++passes_in_sub >= c) renderer_submit();
    }
    st.rt_dirty = false;
    VkCommandBuffer cb = vk_cmd();
    vk_full_barrier(cb);  // passes, copies and dispatches see each other's results
    {
        NvnTexture *t0n = st.rt.ncolor ? st.rt.color[0] : NULL;
        dl_note("pass %d color %ux%u fmt %#x depth %p", st.rt.ncolor, t0n ? t0n->width : 0, t0n ? t0n->height : 0, t0n ? t0n->format : 0,
                (void *)st.rt.depth);
    }
    if (g_gpuprof_frame) {
        NvnTexture *t0 = st.rt.ncolor ? st.rt.color[0] : NULL;
        // (color: the game's size for the target; drawn: what is rendered - the render scale applied, as the pass's area)
        const TexBackend *tb = t0 ? t0->backend : NULL;
        float dsx = tb && tb->scalable ? tb->sx : 1, dsy = tb && tb->scalable ? tb->sy : 1;
        gp_mark(cb, "pass: %d color %ux%u (drawn %.0fx%.0f) fmt %#x, depth %s", st.rt.ncolor, t0 ? t0->width : 0,
                t0 ? t0->height : 0, t0 ? t0->width * dsx : 0, t0 ? t0->height * dsy : 0, t0 ? t0->format : 0,
                st.rt.depth ? "yes" : "no");
    }
    VkRenderingAttachmentInfo ca[8], da = {0}, sa = {0};
    uint32_t w = 0, minw = UINT32_MAX, minh = UINT32_MAX;  // w: first attachment seen
    pass_ncolor = (uint32_t)st.rt.ncolor;
    pass_samples = 1;
    for (int i = 0; i < st.rt.ncolor; i++) {
        NvnTexture *t = st.rt.color[i];
        ca[i] = (VkRenderingAttachmentInfo){.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
        pass_color[i] = VK_FORMAT_UNDEFINED;
        if (!t) continue;
        renderer_mark_gpu_owned(t);
        VkImageView v = vk_view(t, &st.rt.cview[i], st.rt.has_cview[i], true, TEXTYPE_2D);
        TexBackend *b = t->backend;
        if (!v) continue;
        ca[i].imageView = v;
        ca[i].imageLayout = VK_IMAGE_LAYOUT_GENERAL;
        ca[i].loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
        ca[i].storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        bool fresh = (int)renderer_texture_level_fresh(t) | (int)renderer_texture_frame_fresh(t);  // both: each marks its state
        if (renderer_texture_first_write(t) || fresh) {
            ca[i].loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
            ca[i].clearValue.color.float32[3] = fresh ? 0.0f : 1.0f;
        }
        if (pend_cmask & (1u << i)) { ca[i].loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR; ca[i].clearValue.color = pend_cval[i]; }
        pass_color[i] = st.rt.has_cview[i] && (st.rt.cview[i].setmask & 4) && vk_format(t->format) == b->format
                      ? vk_format(st.rt.cview[i].format) : b->format;
        pass_color[i] = vk_view_format(b, pass_color[i]);  // (g_vk.lean_usage: the format the view really has)
        uint32_t lv = st.rt.has_cview[i] && (st.rt.cview[i].setmask & 1) ? st.rt.cview[i].base_level : 0;
        uint32_t ew = level_extent(b->width, lv), eh = level_extent(b->height, lv);
        if (!w) { renderer_texture_scale(t, &pass_sx, &pass_sy); w = ew; }
        if (ew < minw) minw = ew;
        if (eh < minh) minh = eh;
        pass_samples = b->samples;
    }
    // Bound color slots without a texture / view stay as VK_NULL_HANDLE attachments (legal), but Intel's Windows
    // driver for UHD 630 (Vulkan 1.3.215) crashes in vkCmdBeginRendering reading near a null pointer on the title
    // screen's first clear (issues #8, #46). Empty slots at the end are left out (pipelines and clears follow
    // pass_ncolor); one in the middle, or a pass with no attachment at all, is logged once for the next report.
    while (pass_ncolor && !ca[pass_ncolor - 1].imageView) pass_ncolor--;
    static bool logged_hole;
    for (uint32_t i = 0; i < pass_ncolor && !logged_hole; i++)
        if (!ca[i].imageView) {
            logged_hole = true;
            LOG("[vk] pass with an empty color slot %u of %u (texture %s)\n", i, pass_ncolor, st.rt.color[i] ? "without a view" : "none");
        }
    pass_depth = pass_stencil = VK_FORMAT_UNDEFINED;
    bool has_d = false, has_s = false;
    if (st.rt.depth) {
        renderer_mark_gpu_owned(st.rt.depth);
        VkImageView v = vk_view(st.rt.depth, &st.rt.dview, st.rt.has_dview, true, TEXTYPE_2D);
        TexBackend *b = st.rt.depth->backend;
        if (v && renderer_format_is_depth(st.rt.depth->format)) {
            VkRenderingAttachmentInfo a = {.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO, .imageView = v,
                                           .imageLayout = VK_IMAGE_LAYOUT_GENERAL, .loadOp = VK_ATTACHMENT_LOAD_OP_LOAD,
                                           .storeOp = VK_ATTACHMENT_STORE_OP_STORE};
            if (b->aspect & VK_IMAGE_ASPECT_DEPTH_BIT) { da = a; has_d = true; pass_depth = b->format; }
            if (b->aspect & VK_IMAGE_ASPECT_STENCIL_BIT) { sa = a; has_s = true; pass_stencil = b->format; }
            if (pend_d && has_d) { da.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR; da.clearValue.depthStencil.depth = pend_dval; depth_read_safe = NULL; }
            if (pend_s && has_s) { sa.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR; sa.clearValue.depthStencil.stencil = pend_sval; }
            uint32_t lv = st.rt.has_dview && (st.rt.dview.setmask & 1) ? st.rt.dview.base_level : 0;
            uint32_t ew = level_extent(b->width, lv), eh = level_extent(b->height, lv);
            if (!w) { renderer_texture_scale(st.rt.depth, &pass_sx, &pass_sy); w = ew; }
            if (ew < minw) minw = ew;
            if (eh < minh) minh = eh;
            if (!pass_ncolor) pass_samples = b->samples;
        }
    }
    if (!w) {
        pass_sx = pass_sy = 1; minw = minh = 16;
        static bool logged_none;
        if (!logged_none) logged_none = true, LOG("[vk] pass with no attachments (%d color slots bound)\n", st.rt.ncolor);
    }
    // A pass with depth / stencil but no color attachment gets a throwaway one on Intel (LARECOMP_VK_PLACEHOLDER_COLOR=0 /
    // 1 overrides): the UHD 630's Windows driver (Vulkan 1.3.215) crashes in the vkCmdBeginRendering after such a pass,
    // reading near a null pointer (issues #8, #46). Pipelines and clears follow pass_ncolor / pass_color as usual.
    static int placeholder = -1;
    if (placeholder < 0) {
        const char *e = getenv("LARECOMP_VK_PLACEHOLDER_COLOR");
        placeholder = e ? atoi(e) != 0 : g_vk.props.vendorID == 0x8086;
    }
    bool placed = false;
    if (placeholder && !pass_ncolor && (has_d || has_s)) {
        VkImageView v = vk_dummy_color_view(minw, minh, pass_samples);
        if (v) {
            ca[0] = (VkRenderingAttachmentInfo){.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO, .imageView = v,
                                                .imageLayout = VK_IMAGE_LAYOUT_GENERAL, .loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE,
                                                .storeOp = VK_ATTACHMENT_STORE_OP_DONT_CARE};
            pass_color[0] = VK_FORMAT_R8_UNORM;
            pass_ncolor = 1;
            placed = true;
        }
    }
    pass_w = minw; pass_h = minh;
    VkRenderingInfo ri = {.sType = VK_STRUCTURE_TYPE_RENDERING_INFO, .renderArea = {{0, 0}, {minw, minh}}, .layerCount = 1,
                          .colorAttachmentCount = pass_ncolor, .pColorAttachments = pass_ncolor ? ca : NULL,
                          .pDepthAttachment = has_d ? &da : NULL, .pStencilAttachment = has_s ? &sa : NULL};
    // LARECOMP_VK_LOG_PASSES=<n> (default 300 with =1): each of the first n passes before it begins - an Intel crash
    // inside vkCmdBeginRendering (issues #8, #46) ends the log on the pass the driver choked on
    static long log_passes = -1;
    if (log_passes < 0) {
        log_passes = getenv("LARECOMP_VK_LOG_PASSES") ? atol(getenv("LARECOMP_VK_LOG_PASSES")) : 0;
        if (log_passes == 1) log_passes = 300;
    }
    if (log_passes > 0) {
        log_passes--;
        LOG("[vk] pass %ux%u: %u color", minw, minh, pass_ncolor);
        for (uint32_t i = 0; i < pass_ncolor; i++) {
            TexBackend *b = !placed && st.rt.color[i] ? st.rt.color[i]->backend : NULL;
            LOG(" [%u: fmt %d view %s %s", i, pass_color[i], ca[i].imageView ? "yes" : "none", placed ? "placeholder"
                : ca[i].loadOp == VK_ATTACHMENT_LOAD_OP_CLEAR ? "clear" : "load");
            // (the image under it: its own format, size, levels / layers, samples; the view's first level and layer)
            if (b) LOG(", image fmt %d %ux%u lv %u ly %u s %u, view lv %u ly %u", b->format, b->width, b->height, b->levels,
                       b->layers, b->samples, st.rt.has_cview[i] && (st.rt.cview[i].setmask & 1) ? st.rt.cview[i].base_level : 0,
                       st.rt.has_cview[i] && (st.rt.cview[i].setmask & 2) ? st.rt.cview[i].min_layer : 0);
            LOG("]");
        }
        if (has_d || has_s)
            LOG(", depth %s fmt %d, stencil %s fmt %d (same view %s, layout %d, load op %d / %d)", has_d ? "yes" : "no",
                pass_depth, has_s ? "yes" : "no", pass_stencil, has_d && has_s && da.imageView == sa.imageView ? "yes" : "no",
                has_d ? da.imageLayout : sa.imageLayout, has_d ? da.loadOp : -1, has_s ? sa.loadOp : -1);
        else LOG(", no depth / stencil");
        LOG(", samples %u\n", pass_samples);
    }
    pend_cmask = 0; pend_d = pend_s = false;  // (taken by this pass)
    pend_hold--;
    rec_CmdBeginRendering(cb, &ri);
    ss_forget();  // (whatever ran between the passes may have set its own state)
    in_pass = true;
    vp_sx = pass_sx; vp_sy = pass_sy; vp_ox = 0; vp_oy = 0;
    stat_passes++;
    if (prof) prof_pass += SDL_GetTicksNS() - bp0;
}

static void pass_size(int *w, int *h) {
    *w = *h = 0;
    for (int i = 0; i < st.rt.ncolor && !*w; i++)
        if (st.rt.color[i]) { *w = (int)st.rt.color[i]->width; *h = (int)st.rt.color[i]->height; }
    if (!*w && st.rt.depth) { *w = (int)st.rt.depth->width; *h = (int)st.rt.depth->height; }
    *w = (int)lroundf(*w * pass_sx);
    *h = (int)lroundf(*h * pass_sy);
}

static VkRect2D scissor_rect(void) {
    int w, h;
    pass_size(&w, &h);
    if (!w) return (VkRect2D){{0, 0}, {pass_w, pass_h}};
    int x = st.scissor[0][0], y = st.scissor[0][1], sw = st.scissor[0][2], sh = st.scissor[0][3];
    if (vp_sx != 1 || vp_sy != 1 || vp_ox != 0 || vp_oy != 0) {
        double x0 = floor(x * (double)vp_sx + vp_ox), y0 = floor(y * (double)vp_sy + vp_oy);
        double x1 = ceil(((double)x + sw) * vp_sx + vp_ox), y1 = ceil(((double)y + sh) * vp_sy + vp_oy);
        if (sw >= 16384) x1 = 1e9;
        if (sh >= 16384) y1 = 1e9;
        if (x1 > 1e9) x1 = 1e9;
        if (y1 > 1e9) y1 = 1e9;
        x = (int)x0; y = (int)y0; sw = (int)(x1 - x0); sh = (int)(y1 - y0);
    }
    if (x < 0) { sw += x; x = 0; }
    if (y < 0) { sh += y; y = 0; }
    if (w > (int)pass_w) w = (int)pass_w;
    if (h > (int)pass_h) h = (int)pass_h;
    if (x >= w || y >= h) { x = y = 0; sw = sh = 0; }
    if (x + sw > w) sw = w - x;
    if (y + sh > h) sh = h - y;
    if (sw < 0) sw = 0;
    if (sh < 0) sh = 0;
    return (VkRect2D){{x, y}, {(uint32_t)sw, (uint32_t)sh}};
}

static void apply_scissor(void) {
    VkRect2D r = scissor_rect();
    if (!ss_need(SS_SC, !memcmp(&r, &ss.sc, sizeof r))) return;
    ss.sc = r;
    rec_CmdSetScissor(vk_cmd(), 0, 1, &r);
}

// Metal convention (y up in NDC, origin top-left) through a negative-height viewport.
static void set_viewport(float x, float y, float w, float h, float zn, float zf) {
    if (w <= 0) w = 1;
    if (h == 0) h = 1;
    VkViewport vp = {x, y + h, w, -h, fminf(fmaxf(zn, 0), 1), fminf(fmaxf(zf, 0), 1)};
    if (!ss_need(SS_VP, !memcmp(&vp, &ss.vp, sizeof vp))) return;
    ss.vp = vp;
    rec_CmdSetViewport(vk_cmd(), 0, 1, &vp);
}

// ================================================================== clears
static VkPipelineLayout pc_layout(void) {  // push constants only (clears)
    static VkPipelineLayout l;
    if (!l) {
        VkPushConstantRange r = {VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, 32};
        VkPipelineLayoutCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .pushConstantRangeCount = 1,
                                         .pPushConstantRanges = &r};
        VK_CHECK(vkCreatePipelineLayout(g_vk.dev, &ci, NULL, &l));
    }
    return l;
}

static const VkDynamicState DYN[] = {
    VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR, VK_DYNAMIC_STATE_DEPTH_BIAS, VK_DYNAMIC_STATE_BLEND_CONSTANTS,
    VK_DYNAMIC_STATE_STENCIL_COMPARE_MASK, VK_DYNAMIC_STATE_STENCIL_WRITE_MASK, VK_DYNAMIC_STATE_STENCIL_REFERENCE,
    VK_DYNAMIC_STATE_CULL_MODE, VK_DYNAMIC_STATE_FRONT_FACE, VK_DYNAMIC_STATE_PRIMITIVE_TOPOLOGY,
    VK_DYNAMIC_STATE_DEPTH_TEST_ENABLE, VK_DYNAMIC_STATE_DEPTH_WRITE_ENABLE, VK_DYNAMIC_STATE_DEPTH_COMPARE_OP,
    VK_DYNAMIC_STATE_STENCIL_TEST_ENABLE, VK_DYNAMIC_STATE_STENCIL_OP, VK_DYNAMIC_STATE_DEPTH_BIAS_ENABLE,
    VK_DYNAMIC_STATE_PRIMITIVE_RESTART_ENABLE};
#define NDYN (sizeof DYN / sizeof DYN[0])

// Fixed-function state that isn't part of a pipeline is set explicitly on every bind (it persists across pipelines).
static void dyn_defaults(VkCommandBuffer cb) {
    rec_CmdSetDepthBias(cb, 0, 0, 0);
    rec_CmdSetDepthBiasEnable(cb, VK_FALSE);
    float bc[4] = {0, 0, 0, 0};
    rec_CmdSetBlendConstants(cb, bc);
    rec_CmdSetStencilCompareMask(cb, VK_STENCIL_FACE_FRONT_AND_BACK, 0xFF);
    rec_CmdSetStencilWriteMask(cb, VK_STENCIL_FACE_FRONT_AND_BACK, 0xFF);
    rec_CmdSetStencilReference(cb, VK_STENCIL_FACE_FRONT_AND_BACK, 0);
    rec_CmdSetCullMode(cb, VK_CULL_MODE_NONE);
    rec_CmdSetFrontFace(cb, VK_FRONT_FACE_COUNTER_CLOCKWISE);
    rec_CmdSetPrimitiveTopology(cb, VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST);
    rec_CmdSetDepthTestEnable(cb, VK_FALSE);
    rec_CmdSetDepthWriteEnable(cb, VK_FALSE);
    rec_CmdSetDepthCompareOp(cb, VK_COMPARE_OP_ALWAYS);
    rec_CmdSetStencilTestEnable(cb, VK_FALSE);
    rec_CmdSetStencilOp(cb, VK_STENCIL_FACE_FRONT_AND_BACK, VK_STENCIL_OP_KEEP, VK_STENCIL_OP_KEEP, VK_STENCIL_OP_KEEP,
                      VK_COMPARE_OP_ALWAYS);
    rec_CmdSetPrimitiveRestartEnable(cb, VK_FALSE);
}

typedef struct { uint64_t key; VkPipeline pipe; } PipeEnt;
#define CLEAR_TAB 256
static PipeEnt clear_tab[CLEAR_TAB];

// This AMD driver draws nothing from a pipeline with fixed vertex input while dynamic vertex input is enabled.
// These triangles are generated from gl_VertexIndex and have no attributes, so the dynamic state is an empty layout.
// Without it the movie and the upscaler present uninitialised memory (red noise) while the audio plays.
static void fullscreen_vertex_dyn(VkDynamicState *dyn, uint32_t *n, uint32_t cap) {
    if (g_vk.vids && *n < cap) dyn[(*n)++] = VK_DYNAMIC_STATE_VERTEX_INPUT_EXT;
}
static void fullscreen_vertex_bind(VkCommandBuffer cb) {
    if (!g_vk.vids) return;
    VkVertexInputBindingDescription2EXT b = {.sType = VK_STRUCTURE_TYPE_VERTEX_INPUT_BINDING_DESCRIPTION_2_EXT};
    VkVertexInputAttributeDescription2EXT a = {.sType = VK_STRUCTURE_TYPE_VERTEX_INPUT_ATTRIBUTE_DESCRIPTION_2_EXT};
    rec_CmdSetVertexInputEXT(cb, 0, &b, 0, &a);
    ss_forget();  // the next game draw must set its own layout again
}

static VkPipeline clear_pipeline(int index, int kind, uint32_t mask, bool depth, bool stencil) {
    uint64_t key = 0xcbf29ce484222325ull;
#define MIX(v) do { uint64_t v_ = (uint64_t)(v); for (int b_ = 0; b_ < 8; b_++) { key ^= (v_ >> (b_ * 8)) & 0xFF; key *= 0x100000001B3ull; } } while (0)
    MIX(index); MIX(kind); MIX(mask); MIX(depth); MIX(stencil); MIX(pass_ncolor); MIX(pass_depth); MIX(pass_stencil); MIX(pass_samples);
    for (uint32_t i = 0; i < pass_ncolor; i++) MIX(pass_color[i]);
    uint32_t slot = (uint32_t)key & (CLEAR_TAB - 1);
    for (int p = 0; p < CLEAR_TAB; p++, slot = (slot + 1) & (CLEAR_TAB - 1)) {
        if (clear_tab[slot].key == key) return clear_tab[slot].pipe;
        if (!clear_tab[slot].key) break;
    }
    char fsname[32];
    if (index >= 0) snprintf(fsname, sizeof fsname, "clear.frag.%c%d", kind == 1 ? 'i' : kind == 2 ? 'u' : 'f', index);
    else snprintf(fsname, sizeof fsname, "clear.frag.none");
    VkPipelineShaderStageCreateInfo stages[2] = {
        {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_VERTEX_BIT,
         .module = vk_builtin_shader("clear.vert"), .pName = "main"},
        {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_FRAGMENT_BIT,
         .module = vk_builtin_shader(fsname), .pName = "main"}};
    VkPipelineVertexInputStateCreateInfo vi = {.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
    VkPipelineInputAssemblyStateCreateInfo ia = {.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,
                                                 .topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST};
    VkPipelineViewportStateCreateInfo vs = {.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO, .viewportCount = 1, .scissorCount = 1};
    VkPipelineRasterizationStateCreateInfo rs = {.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO,
                                                 .polygonMode = VK_POLYGON_MODE_FILL, .lineWidth = 1};
    VkPipelineMultisampleStateCreateInfo ms = {.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO,
                                               .rasterizationSamples = (VkSampleCountFlagBits)pass_samples};
    VkPipelineDepthStencilStateCreateInfo ds = {.sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
    VkPipelineColorBlendAttachmentState cba[8] = {0};
    for (uint32_t i = 0; i < pass_ncolor; i++)
        if ((int)i == index) cba[i].colorWriteMask = mask & 0xF;
    VkPipelineColorBlendStateCreateInfo cb = {.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO,
                                              .attachmentCount = pass_ncolor, .pAttachments = cba};
    VkDynamicState dyn[NDYN + 1];
    memcpy(dyn, DYN, sizeof DYN);
    uint32_t ndyn = NDYN;
    fullscreen_vertex_dyn(dyn, &ndyn, NDYN + 1);
    VkPipelineDynamicStateCreateInfo dy = {.sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO,
                                           .dynamicStateCount = ndyn, .pDynamicStates = dyn};
    VkPipelineRenderingCreateInfo rinfo = {.sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO, .colorAttachmentCount = pass_ncolor,
                                           .pColorAttachmentFormats = pass_color, .depthAttachmentFormat = pass_depth,
                                           .stencilAttachmentFormat = pass_stencil};
    VkGraphicsPipelineCreateInfo pi = {.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, .pNext = &rinfo, .stageCount = 2,
                                       .pStages = stages, .pVertexInputState = &vi, .pInputAssemblyState = &ia, .pViewportState = &vs,
                                       .pRasterizationState = &rs, .pMultisampleState = &ms, .pDepthStencilState = &ds,
                                       .pColorBlendState = &cb, .pDynamicState = &dy, .layout = pc_layout()};
    VkPipeline p = VK_NULL_HANDLE;
    if (vkCreateGraphicsPipelines(g_vk.dev, g_vk.pcache, 1, &pi, NULL, &p) != VK_SUCCESS) LOG("[vk] clear pipeline failed\n");
    clear_tab[slot].key = key;
    clear_tab[slot].pipe = p;
    return p;
}

// (clear fold) the scissor covers t whole, and the view is its first level and layer
static bool clear_covers(NvnTexture *t, bool has_view, const NvnTextureView *v) {
    if (!t) return false;
    if (has_view && (((v->setmask & 1) && v->base_level) || ((v->setmask & 2) && v->min_layer))) return false;
    return st.scissor[0][0] <= 0 && st.scissor[0][1] <= 0 && (int64_t)st.scissor[0][0] + st.scissor[0][2] >= (int64_t)t->width &&
           (int64_t)st.scissor[0][1] + st.scissor[0][3] >= (int64_t)t->height;
}

static void clear(int index, int kind, const void *color, uint32_t mask, bool depth, float dval, bool stencil, uint32_t sval,
                  uint32_t smask) {
    if (clear_fold_on() && (!in_pass || st.rt_dirty) && (index < 0 || (mask & 0xF) == 0xF) && (!stencil || (smask & 0xFF) == 0xFF)) {
        bool ok = true;
        if (index >= 0) ok = index < st.rt.ncolor && clear_covers(st.rt.color[index], st.rt.has_cview[index], &st.rt.cview[index]);
        if (ok && (depth || stencil)) ok = st.rt.depth && clear_covers(st.rt.depth, st.rt.has_dview, &st.rt.dview);
        if (ok && (index >= 0 || depth || stencil)) {  // (pending: the pass begins with it)
            if (index >= 0) { pend_cmask |= (uint8_t)(1u << index); memcpy(&pend_cval[index], color, 16); }
            if (depth) { pend_d = true; pend_dval = dval; depth_read_safe = NULL; }
            if (stencil) { pend_s = true; pend_sval = sval; }
            stat_clear_folded++;
            return;
        }
    }
    begin_pass();
    VkCommandBuffer cb = vk_cmd();
    vp_sx = pass_sx; vp_sy = pass_sy; vp_ox = 0; vp_oy = 0;
    VkRect2D rect = scissor_rect();
    if (!rect.extent.width || !rect.extent.height) return;
    if (index >= 0 && (index >= (int)pass_ncolor || pass_color[index] == VK_FORMAT_UNDEFINED)) return;
    bool simple = (index < 0 || (mask & 0xF) == 0xF) && (!stencil || (smask & 0xFF) == 0xFF);
    if (simple) {
        VkClearAttachment a[2];
        uint32_t n = 0;
        if (index >= 0) {
            a[n] = (VkClearAttachment){.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT, .colorAttachment = (uint32_t)index};
            memcpy(a[n].clearValue.color.float32, color, 16);
            n++;
        }
        VkImageAspectFlags dsa = (depth && pass_depth ? VK_IMAGE_ASPECT_DEPTH_BIT : 0) | (stencil && pass_stencil ? VK_IMAGE_ASPECT_STENCIL_BIT : 0);
        if (dsa) a[n++] = (VkClearAttachment){.aspectMask = dsa, .clearValue.depthStencil = {dval, sval}}, depth_read_safe = NULL;
        VkClearRect cr = {rect, 0, 1};
        if (n) rec_CmdClearAttachments(cb, n, a, 1, &cr);
        return;
    }
    VkPipeline p = clear_pipeline(index, kind, mask, depth, stencil);
    if (!p) return;
    rec_CmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, p);
    ss_forget();  // (its own pipeline and state: the next draw sets everything again)
    dyn_defaults(cb);
    if (depth) { rec_CmdSetDepthTestEnable(cb, VK_TRUE); rec_CmdSetDepthWriteEnable(cb, VK_TRUE); }
    if (stencil) {
        rec_CmdSetStencilTestEnable(cb, VK_TRUE);
        rec_CmdSetStencilOp(cb, VK_STENCIL_FACE_FRONT_AND_BACK, VK_STENCIL_OP_KEEP, VK_STENCIL_OP_REPLACE, VK_STENCIL_OP_REPLACE,
                          VK_COMPARE_OP_ALWAYS);
        rec_CmdSetStencilWriteMask(cb, VK_STENCIL_FACE_FRONT_AND_BACK, smask);
        rec_CmdSetStencilReference(cb, VK_STENCIL_FACE_FRONT_AND_BACK, sval);
    }
    int w, h;
    pass_size(&w, &h);
    VkViewport vp = {0, 0, (float)(w ? w : (int)pass_w), (float)(h ? h : (int)pass_h), 0, 1};
    rec_CmdSetViewport(cb, 0, 1, &vp);
    rec_CmdSetScissor(cb, 0, 1, &rect);
    float pc[8] = {0};
    if (color) memcpy(pc, color, 16);
    pc[4] = dval;
    rec_CmdPushConstants(cb, pc_layout(), VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, 32, pc);
    fullscreen_vertex_bind(cb);
    rec_CmdDraw(cb, 3, 1, 0, 0);
}

// ================================================================== programs
#define MAX_BIND 96
typedef struct {
    ShaderInfo *vi, *fi;
    bool code_is_host;
    bool optimize_fragment;
    uint64_t code[2], cmax[2];  // translation inputs (copied: translated on the translator thread)
    ShaderKey vkey, fkey;
    VkShaderModule vs, fs;
    VkShaderModule fs_late;  // (lazy chunks) fs without early fragment tests, for alpha to coverage pipelines; or NULL
    VkBindingInfo binds[MAX_BIND];
    int nbinds;
    uint64_t code_gs, gs_hash; uint8_t *gcode; size_t gcode_n; VkShaderModule gs;  // SwitchRecomp: a real geometry stage (descriptor set 3)
    VkDescriptorSetLayout set_layout[4];  // [2] (compute: [1]): the heap chunk set (gmem_chunk_layout)
    VkPipelineLayout layout;
    // (fast linking, g_vk.gpl) the layouts of its pre-rasterization and fragment shader libraries (independent sets:
    // only that stage's set), and what each stage's library is built from by content: its SPIR-V, its set's bindings
    VkPipelineLayout lib_layout[2];
    uint64_t spv_hash[3], set_hash[2];  // spv: vs, fs, fs_late
    bool vs_uses_vid;
    _Atomic int state;  // 0 building, 1 ready, 2 failed
    uint64_t prep_vh, prep_fh;  // (prepared programs: their code hashes, for LARECOMP_PREP_CHECK)
    ShaderFp fp[2];             // (stale-program detector, shader_prep.h; compute: [0]; touched by the replay only)
    struct PipeMemo *pmemo;     // (render thread) draw_'s pipeline key memo for this program
    bool reuse;                 // set reuse (stage_set): some uniform buffers are dynamic, sets are kept while their contents repeat
    uint32_t scnext[2];         // (SWR_LAS_SETS_X) next way to replace
    struct SetCache *scache[2]; // (render thread) stage_set's last set per set index
} Prog;

// ---- descriptor set reuse (graphics programs; port of vk-draw-cpu-2 d50bbce)
// Every draw allocated and wrote two descriptor sets (~20 descriptors) although most repeat the previous draw's of
// the same program: the textures and samplers are the same, and the uniform buffers are copies in the same transient
// ring buffer at new offsets. With the uniform buffers that move per draw declared dynamic (their offsets go to
// vkCmdBindDescriptorSets), the set's contents (buffers, ranges, views, samplers) repeat, so stage_set keeps the last
// set of each program and set index and binds it again while what it would write is identical. A kept set belongs to
// the pending submission (its pools are reset with the slot) and to the current view generation; buffers bound in
// sets are destroyed deferred (after the submissions using them), or at a reboot (ds_gen).
// LARECOMP_VK_NO_SET_REUSE=1: no dynamic buffers, a new set per draw, as before.
static int set_reuse = -1;
static uint32_t ds_gen;  // bumped when a buffer bound in sets may be destroyed at once (reboot)
static bool set_reuse_on(void) {
    if (set_reuse < 0) set_reuse = getenv("LARECOMP_VK_NO_SET_REUSE") == NULL;
    return set_reuse;
}
static bool is_ubo(VkDescriptorType t) { return t == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER || t == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC; }
// Up to the device's limit for the whole pipeline layout (8 or more; NVIDIA 15, AMD 16), the uniform buffers whose
// copies move most: the game's constant buffers (bindings 2-16), the scale table (18), the driver constants (0), the
// tint (19), then the compiler constants (1: one copy per submission). (Build workers: before the program is ready.)
static void mark_dynamic(Prog *p) {
    if (!set_reuse_on()) return;
    uint32_t lim = g_vk.props.limits.maxDescriptorSetUniformBuffersDynamic, n = 0;
    if (lim > 32) lim = 32;
    // (SwitchRecomp) each stage's set gets its own fixed share (vertex half, fragment the rest), so a stage's set layout
    // never depends on the shader it is paired with: shader libraries made for one shader alone (at install) fit every
    // program it is in. SWR_LAS_SHARED_DYNAMIC=1: one budget for both, in order (the old way).
    static int shared = -1;  // (experimental, with SWR_LAS_SOLO_SHADERS=1 only; the 0.5 release keeps the shared budget)
    if (shared < 0) shared = getenv("SWR_LAS_SOLO_SHADERS") == NULL || getenv("SWR_LAS_SHARED_DYNAMIC") != NULL;
    uint32_t per[2] = {lim / 2, lim - lim / 2}, ns[2] = {0, 0};
    static const int8_t tier_of[20] = {2, 4, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, -1, 1, 3};
    for (int tier = 0; tier <= 4; tier++)
        for (int i = 0; i < p->nbinds && n < lim; i++) {
            VkBindingInfo *b = &p->binds[i];
            if (b->set > 1 || b->type != VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER || b->binding >= 20 || tier_of[b->binding] != tier) continue;
            if (!shared && ns[b->set] >= per[b->set]) continue;
            b->type = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC;
            ns[b->set]++;
            n++;
        }
    p->reuse = true;
    static _Atomic int logged, logged_left;  // (the limit once; programs left with static buffers: the first 4)
    int left = 0;
    for (int i = 0; i < p->nbinds; i++) left += p->binds[i].type == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER && p->binds[i].set <= 1;
    if (!atomic_exchange(&logged, 1) || (left && atomic_fetch_add(&logged_left, 1) < 4))
        LOG("[vk] set reuse: %u dynamic uniform buffers allowed; a program with %u dynamic, %d left static\n", lim, n, left);
}

// SwitchRecomp: compute sets reused too. A fight frame makes ~330 dispatches and each allocated and wrote a new set
// (~8 us apiece, ~2.5 ms of the render thread a frame): the per-dispatch parts - constant buffer copies, the fast-copy
// table (GMap) and the dispatch's place in gfast_buf - move to dynamic offsets, so a program's set repeats.
// SWR_LAS_CS_SET_REUSE=1: on. OFF by default: tried 2026-11-17 (1440p fight), sets written stayed ~the same
// (129k vs 137k per 2 s) and dispatch CPU time didn't drop (23.2 vs 21.9 us) - something else in a compute set
// (likely its texel buffer views) changes per dispatch. (GLSL programs only.)
static void mark_dynamic_cs(Prog *p) {
    static int on = -1;
    if (on < 0) { const char *e = getenv("SWR_LAS_CS_SET_REUSE"); on = e && atoi(e) != 0 && set_reuse_on(); }
    if (!on) return;
    uint32_t lu = g_vk.props.limits.maxDescriptorSetUniformBuffersDynamic, ls = g_vk.props.limits.maxDescriptorSetStorageBuffersDynamic;
    uint32_t nu = 0, ns = 0;
    for (int i = 0; i < p->nbinds; i++) {
        VkBindingInfo *b = &p->binds[i];
        if (b->set != 0) continue;
        if (b->type == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER && (b->binding < 17 || b->binding == GMAP_BUFFER_INDEX) && nu < lu) {
            b->type = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC; nu++;
        } else if (b->type == VK_DESCRIPTOR_TYPE_STORAGE_BUFFER && b->binding == GFAST_BUFFER_INDEX && ns < ls) {
            b->type = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC; ns++;
        }
    }
    p->reuse = true;
}

static uint64_t hmix(uint64_t h, const void *p, size_t n);
static VkPipelineLayout make_layout(Prog *p, int nsets, VkShaderStageFlags s0, VkShaderStageFlags s1) {
    p->set_layout[0] = vk_set_layout(p->binds, p->nbinds, 0, s0);
    if (nsets > 1) p->set_layout[1] = vk_set_layout(p->binds, p->nbinds, 1, s1);
    bool gm = gc_shift && ((p->vi && p->vi->uses_gmem) || (p->fi && p->fi->uses_gmem));
    if (gm) p->set_layout[nsets++] = gmem_chunk_layout();
    if (p->gs) {  // (set 3; set 2 stays the chunk set, an empty one here without chunks)
        if (!gm) p->set_layout[nsets++] = vk_set_layout(p->binds, 0, 2, 0);
        p->set_layout[nsets++] = vk_set_layout(p->binds, p->nbinds, 3, VK_SHADER_STAGE_GEOMETRY_BIT);
    }
    // (lazy chunks, vertex / fragment: the storage buffers' chunks as push constants, shader.h GMEM_DIRECT_MAX)
    VkPushConstantRange gd = {VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, 16 * GMEM_DIRECT_MAX};
    bool direct = gm && gc_lazy && s1 == VK_SHADER_STAGE_FRAGMENT_BIT;
    // (fast linking) graphics layouts with independent sets: each stage's library is built with a layout of its own
    // set only, so it does not depend on the shader it is paired with
    bool indep = g_vk.gpl && s1 == VK_SHADER_STAGE_FRAGMENT_BIT;
    VkPipelineLayoutCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .setLayoutCount = (uint32_t)nsets,
                                     .pSetLayouts = p->set_layout, .pushConstantRangeCount = direct ? 1 : 0,
                                     .pPushConstantRanges = direct ? &gd : NULL};
#ifdef VK_EXT_graphics_pipeline_library
    if (indep) ci.flags = VK_PIPELINE_LAYOUT_CREATE_INDEPENDENT_SETS_BIT_EXT;
#endif
    VkPipelineLayout l;
    VK_CHECK(vkCreatePipelineLayout(g_vk.dev, &ci, NULL, &l));
#ifdef VK_EXT_graphics_pipeline_library
    if (indep) {
        for (int st_ = 0; st_ < 2; st_++) {  // [0] pre-rasterization: sets 0 (and 3), [1] fragment: set 1; the chunk set in both
            VkDescriptorSetLayout sl[4] = {0};
            for (int i = 0; i < nsets; i++) sl[i] = (i == 0 && st_ == 0) || (i == 1 && st_ == 1) || (i == 2 && gm) || (i == 3 && st_ == 0) ? p->set_layout[i] : VK_NULL_HANDLE;
            VkPipelineLayoutCreateInfo li = ci;
            li.pSetLayouts = sl;
            VK_CHECK(vkCreatePipelineLayout(g_vk.dev, &li, NULL, &p->lib_layout[st_]));
        }
        for (int st_ = 0; st_ < 2; st_++) {  // each stage's bindings, by content (with the chunk set and push range it has)
            uint64_t h = 0xcbf29ce484222325ull ^ (uint64_t)(st_ + 1) ^ (gm ? 0x100 : 0) ^ (direct ? 0x200 : 0) ^ (p->gs && !st_ ? 0x400 : 0);
            for (int i = 0; i < p->nbinds; i++)
                if (p->binds[i].set == (uint32_t)st_ || (!st_ && p->binds[i].set == 3)) h = hmix(h, &p->binds[i], sizeof p->binds[i]);
            p->set_hash[st_] = h;
        }
    }
#endif
    return l;
}

static void save_glsl(const char *src, uint64_t addr, const char *suffix) {
    if (!getenv("LARECOMP_SAVE_MSL")) return;
    mkdir("build/glsl", 0755);
    char path[256];
    snprintf(path, sizeof path, "build/glsl/%llx_%s.glsl", (unsigned long long)addr, suffix);
    FILE *f = fopen(path, "w");
    if (f) { fputs(src, f); fclose(f); }
}

void slow_note_build(const char *what, uint64_t ns);  // (slowframe.h: the slow-frame log's counts; every build,
void slow_note_cache_hit(void);                       // and the pipelines the driver's cache had)
ShaderInfo *slow_translate(const uint8_t *code, size_t max_size, int stage, const ShaderKey *key);
#define maxwell_translate slow_translate  // (the translations below: counted and timed for the slow-frame log)
#define SLOW_FEEDBACK(info) VkPipelineCreationFeedback fb_ = {0}; VkPipelineCreationFeedbackCreateInfo fbi_ = \
    {.sType = VK_STRUCTURE_TYPE_PIPELINE_CREATION_FEEDBACK_CREATE_INFO, .pNext = (info).pNext, .pPipelineCreationFeedback = &fb_}; \
    (info).pNext = &fbi_
#define SLOW_FEEDBACK_HIT() do { if (fb_.flags & VK_PIPELINE_CREATION_FEEDBACK_APPLICATION_PIPELINE_CACHE_HIT_BIT) slow_note_cache_hit(); } while (0)

// A build the driver takes over a second for is logged with its shaders: draws and dispatches are skipped until it
// is done, which looked like a rendering bug (the chain chomps' compute with the heap in chunks: never ready).
static void slow_build(uint64_t t0, const char *what, uint64_t code0, uint64_t code1) {
    slow_note_build(what, SDL_GetTicksNS() - t0);
    uint64_t ms = (SDL_GetTicksNS() - t0) / 1000000;
    if (ms < 1000) return;
    static int n;
    if (n++ < 40) LOG("[shader] slow build: %s %llx %llx took %llu ms\n", what, (unsigned long long)code0, (unsigned long long)code1, (unsigned long long)ms);
}

// A fragment shader the translator gave early fragment tests (lazy chunks, translate.c glsl_early_tests): removes the
// OpExecutionMode EarlyFragmentTests (in place; true if there was one). Alpha to coverage drops samples after the
// shader, and with early tests their depth / stencil would already be written: those pipelines take this module.
static bool spirv_strip_early_tests(uint32_t *w, size_t *nwords) {
    for (size_t i = 5; i < *nwords;) {
        uint32_t n = w[i] >> 16, op = w[i] & 0xFFFF;
        if (!n || i + n > *nwords) return false;
        if (op == 54) return false;  // OpFunction: past the execution modes
        if (op == 16 && n == 3 && w[i + 2] == 9) {  // OpExecutionMode %main EarlyFragmentTests
            memmove(w + i, w + i + n, (*nwords - i - n) * sizeof *w);
            *nwords -= n;
            return true;
        }
        i += n;
    }
    return false;
}

static uint32_t *ryu_gs(Prog *p, size_t *nwords);
static void compile_program(void *arg) {
    Prog *p = arg;
    uint64_t t0 = SDL_GetTicksNS();
    int bs = build_begin("modules vs/fs", p->code[0] ? p->code[0] : p->prep_vh, p->code[1] ? p->code[1] : p->prep_fh);
    size_t nv = 0, nf = 0;
    uint32_t *sv = vk_glsl_to_spirv(p->vi->msl, STAGE_VERTEX, "vs", &nv);
    uint32_t *sf = NULL;
    if (sv) {
        sf = p->optimize_fragment ? vk_glsl_to_spirv_optimized_fragment(p->fi->msl, &nf)
                                  : vk_glsl_to_spirv(p->fi->msl, STAGE_FRAGMENT, "fs", &nf);
    }
    if (!sv || !sf) { free(sv); free(sf); atomic_store(&p->state, 2); build_end(bs); return; }
    p->nbinds = vk_reflect(sv, nv, p->binds, MAX_BIND);
    p->nbinds += vk_reflect(sf, nf, p->binds + p->nbinds, MAX_BIND - p->nbinds);
    p->vs = vk_module(sv, nv);
    p->fs = vk_module(sf, nf);
    p->spv_hash[0] = hmix(0xcbf29ce484222325ull, sv, nv * 4);  // (fast linking: the libraries' keys by content)
    p->spv_hash[1] = hmix(0xcbf29ce484222325ull, sf, nf * 4);
    if (p->gcode) {  // SwitchRecomp: the geometry stage, through the Ryujinx translator
        size_t ng = 0;
        uint32_t *sg = ryu_gs(p, &ng);
        if (sg) { p->nbinds += vk_reflect(sg, ng, p->binds + p->nbinds, MAX_BIND - p->nbinds); p->gs = vk_module(sg, ng); free(sg); }
        if (!p->gs) { LOG("[shader] geometry shader %llx: no SPIR-V, the program fails\n", (unsigned long long)p->code_gs); free(sv); free(sf); atomic_store(&p->state, 2); build_end(bs); return; }
    }
    if (spirv_strip_early_tests(sf, &nf)) p->fs_late = vk_module(sf, nf), p->spv_hash[2] = hmix(0xcbf29ce484222325ull, sf, nf * 4);
    free(sv);
    free(sf);
    mark_dynamic(p);
    p->layout = make_layout(p, 2, VK_SHADER_STAGE_VERTEX_BIT, VK_SHADER_STAGE_FRAGMENT_BIT);
    atomic_fetch_add(&stat_compiles, 1);
    if (!p->vs || !p->fs) LOG("[shader] vs/fs %llx %llx: shader module creation failed\n", (unsigned long long)p->code[0], (unsigned long long)p->code[1]);
    atomic_store(&p->state, p->vs && p->fs ? 1 : 2);
    build_end(bs);
    slow_build(t0, "modules vs/fs", p->code[0], p->code[1]);
}

// SwitchRecomp: MUA3's deferred lighting pass (fragment code hash 5461e8a2831fac32, by the hmix of the 0x200 bytes after
// the 0x30 header - the gpuprof "first fs") loops over the lights of each pixel's cluster, with the two per-cluster
// counts (r49 point, r43 second list) read from the cluster table the light compute fills. It trusts them: a garbage
// count ran the loop until the dispatcher's 100000-step guard, and the pass took 14-554 ms of GPU time in big fights
// (a visible freeze). Both counts are capped at 256 (a whole scene has a few hundred lights; a cluster far fewer), so
// real lighting is unchanged and a bad count costs at most a few thousand steps. SWR_LAS_NO_LIGHT_CLAMP=1: off.
static char *light_loop_clamp(uint64_t h, char *msl) {
    if (!msl || getenv("SWR_LAS_NO_LIGHT_CLAMP")) return msl;
    if (h != 0x5461e8a2831fac32ull) return msl;
    static const char *const from[2] = {"{ bool cmp = (r49 <= 0u);", "{ bool cmp = (r43 <= 0u);"};
    static const char *const to[2] = {"r49 = min(r49, 256u); { bool cmp = (r49 <= 0u);", "r43 = min(r43, 256u); { bool cmp = (r43 <= 0u);"};
    for (int k = 0; k < 2; k++) {
        char *at = strstr(msl, from[k]);
        if (!at || strstr(at + 1, from[k])) { LOG("[shader] lighting pass: light count %d not found, left as is\n", k); continue; }
        size_t pre = (size_t)(at - msl), fl = strlen(from[k]), tl = strlen(to[k]), rest = strlen(at + fl);
        char *n = malloc(pre + tl + rest + 1);
        memcpy(n, msl, pre); memcpy(n + pre, to[k], tl); memcpy(n + pre + tl, at + fl, rest + 1);
        free(msl);
        msl = n;
    }
    LOG("[shader] lighting pass: per-cluster light counts capped at 256\n");
    return msl;
}

// (diagnostics) an IEEE half as a float
static float unpack_half(uint16_t h) {
    uint32_t s = (uint32_t)(h >> 15) << 31, e = (h >> 10) & 31, m = h & 1023, u;
    if (!e) { float f = (float)m * (1.0f / 16777216.0f); return s ? -f : f; }
    u = e == 31 ? s | 0x7F800000u | m << 13 : s | (e + 112) << 23 | m << 13;
    float f; memcpy(&f, &u, 4); return f;
}
static void bt_note_hash(uint64_t h, uint32_t mask);
static void bt_note_addr(uint64_t a, uint32_t mask);
static void bt_reset(void);
// Translates both stages (false: failed, logged). Holds the translator for the whole program.
static bool translate_program_now(Prog *p) {
    maxwell_gmem_base = HEAP_BASE;
    maxwell_gmem_size = HEAP_MAX;
    maxwell_gmem_chunk_shift = gmem_chunk_shift();
    pthread_mutex_lock(&translate_lock);
    p->vi = maxwell_translate((const uint8_t *)(p->code_is_host ? (void *)(uintptr_t)p->code[0] : swr_las_pointer(p->code[0])), p->cmax[0], STAGE_VERTEX, &p->vkey);
    if (p->vi->msl) {
        p->fkey.vs_out_mask = p->vi->out_mask;
        const uint8_t *fcode = (const uint8_t *)(p->code_is_host ? (void *)(uintptr_t)p->code[1] : swr_las_pointer(p->code[1]));
        p->fi = maxwell_translate(fcode, p->cmax[1], STAGE_FRAGMENT, &p->fkey);
        if (p->fi->msl && p->cmax[1] >= 0x230) {
            uint64_t hash = 1469598103934665603ull;
            for (int i = 0; i < 0x200; i++) { hash ^= fcode[0x30 + i]; hash *= 0x100000001B3ull; }
            p->fi->msl = light_loop_clamp(hash, p->fi->msl);
            p->optimize_fragment = hash == 0xf0de880485f66dbaull || hash == 0x6903fd91bb2dddb2ull;
        }
    }
    pthread_mutex_unlock(&translate_lock);
    if (!p->vi->msl) {
        LOG("[shader] VS translate failed: %s (code %llx)\n", p->vi->error, (unsigned long long)p->code[0]);
        atomic_store(&p->state, 2);
        return false;
    }
    if (!p->fi->msl) {
        LOG("[shader] FS translate failed: %s\n", p->fi->error);
        atomic_store(&p->state, 2);
        return false;
    }
    p->vs_uses_vid = strstr(p->vi->msl, "gl_VertexIndex") != NULL;
    if (p->code_is_host) { bt_note_hash(p->prep_vh, p->vi->bt_used); bt_note_hash(p->prep_fh, p->fi->bt_used); }  // (prepared)
    else { bt_note_addr(p->code[0], p->vi->bt_used); bt_note_addr(p->code[1], p->fi->bt_used); }
    return true;
}

static void translate_program(void *arg) {
    Prog *p = arg;
    if (!translate_program_now(p)) return;
    save_glsl(p->vi->msl, p->code[0], "vs");
    save_glsl(p->fi->msl, p->code[1], "fs");
    run_job(compile_program, p);
}

// ================================================================== prepared objects (shader_prep.h)
// Built before the game from the shipped variant list; found by content (code hashes + keys) at first use, as code
// addresses differ from run to run. Kept for the whole process (reboots included). prep_lock guards the tables.
static pthread_mutex_t prep_lock = PTHREAD_MUTEX_INITIALIZER;
typedef struct { uint64_t key; void *obj; } PrepEnt;
static PrepEnt *prep_progs, *prep_pipes, *prep_cs;  // program / pipeline / compute content key -> Prog / Pipe / CsProg
static size_t prep_progs_cap, prep_pipes_cap, prep_cs_cap, prep_progs_n, prep_pipes_n, prep_cs_n;
static _Atomic int prep_pending;

static void *prep_get(PrepEnt *t, size_t cap, uint64_t key) {
    if (!cap) return NULL;
    if (!key) key = 1;
    for (size_t j = key & (cap - 1); t[j].key; j = (j + 1) & (cap - 1))
        if (t[j].key == key) return t[j].obj;
    return NULL;
}
static void prep_put(PrepEnt **t, size_t *cap, size_t *n, uint64_t key, void *obj) {
    if (!key) key = 1;
    if (*n * 2 >= *cap) {
        size_t nc = *cap ? *cap * 2 : 1024;
        PrepEnt *nt = calloc(nc, sizeof *nt);
        for (size_t i = 0; i < *cap; i++)
            if ((*t)[i].key) {
                size_t j = (*t)[i].key & (nc - 1);
                while (nt[j].key) j = (j + 1) & (nc - 1);
                nt[j] = (*t)[i];
            }
        free(*t);
        *t = nt, *cap = nc;
    }
    size_t j = key & (*cap - 1);
    while ((*t)[j].key && (*t)[j].key != key) j = (j + 1) & (*cap - 1);
    if (!(*t)[j].key) (*n)++;
    (*t)[j] = (PrepEnt){key, obj};
}
#define PREP_GET(tab, key) ({ pthread_mutex_lock(&prep_lock); void *o_ = prep_get(tab, tab##_cap, key); pthread_mutex_unlock(&prep_lock); o_; })
#define PREP_PUT(tab, key, obj) do { pthread_mutex_lock(&prep_lock); prep_put(&tab, &tab##_cap, &tab##_n, key, obj); pthread_mutex_unlock(&prep_lock); } while (0)

static uint64_t prog_content_key(uint64_t vh, uint64_t fh, const ShaderKey *vkey, const ShaderKey *fkey) {
    uint64_t h = 0xcbf29ce484222325ull;
    const uint64_t c[2] = {vh, fh};
    const uint8_t *b = (const uint8_t *)c;
    for (size_t i = 0; i < sizeof c; i++) { h ^= b[i]; h *= 0x100000001B3ull; }
    b = (const uint8_t *)vkey;
    for (size_t i = 0; i < sizeof *vkey; i++) { h ^= b[i]; h *= 0x100000001B3ull; }
    for (int i = 0; i < 8; i++) { h ^= fkey->rt_kind[i]; h *= 0x100000001B3ull; }
    const uint32_t formats[3]={fkey->buffer_targets,fkey->buffer_uint,fkey->buffer_sint};
    const uint8_t* fmt_bytes=(const uint8_t*)formats;
    for(size_t i=0;i<sizeof formats;i++){h^=fmt_bytes[i];h*=0x100000001B3ull;}
    return h;
}

#define PROG_TAB 4096
static struct { uint64_t key; Prog *prog; } prog_tab[PROG_TAB];

static void prog_fp_check(Prog *p, NvnProgram *np) {  // (the lookups below are by code address: shader_prep.h)
    shader_fp_check(&p->fp[0], &np->stages[0], "vs");
    shader_fp_check(&p->fp[1], &np->stages[1], "fs");
}

// Key memo: draws mostly repeat the program and pipeline state of a recent draw. draw_ compares the inputs of the
// program lookup with the previous lookup's, and those of the pipeline lookup with the last ones of that program
// (plain compares of everything the keys are made from), and reuses the answer instead of hashing the program key
// byte by byte and filling + hashing the ~700-byte PipeKey. The answers are the objects the tables give. key_gen:
// bumped by vk_exec_reset (tables cleared). LARECOMP_VK_NO_KEY_MEMO=1: off.
static int key_memo = -1;
static uint32_t key_gen = 1;
static bool key_memo_on(void) {
    if (key_memo < 0) key_memo = getenv("LARECOMP_VK_NO_KEY_MEMO") == NULL;
    return key_memo;
}

static Prog *get_program_(NvnProgram *np, ShaderKey *vkey, ShaderKey *fkey);
static Prog *get_program(NvnProgram *np, ShaderKey *vkey, ShaderKey *fkey) {
    uint64_t gs_addr = np->stage_mask & 4 ? np->stages[2].code_addr : 0;
    static struct { uint64_t code[2], gs; ShaderKey vkey; uint8_t rt[8]; uint32_t buffer_targets,buffer_uint,buffer_sint; uint32_t gen; Prog *prog; } m;
    bool on = key_memo_on();
    if (on && m.prog && m.gen == key_gen && (np->stage_mask & 3) == 3 && m.gs == gs_addr && m.code[0] == np->stages[0].code_addr &&
        m.code[1] == np->stages[1].code_addr && !memcmp(&m.vkey, vkey, sizeof *vkey) && !memcmp(m.rt, fkey->rt_kind, 8) && m.buffer_targets==fkey->buffer_targets && m.buffer_uint==fkey->buffer_uint && m.buffer_sint==fkey->buffer_sint) {
        prof_prog_memo++;
        prog_fp_check(m.prog, np);  // (as a table hit)
        return m.prog;
    }
    Prog *p = get_program_(np, vkey, fkey);
    if (on && p) {
        m.code[0] = np->stages[0].code_addr; m.code[1] = np->stages[1].code_addr; m.gs = gs_addr;
        m.buffer_targets=fkey->buffer_targets;m.buffer_uint=fkey->buffer_uint;m.buffer_sint=fkey->buffer_sint;
        m.vkey = *vkey; memcpy(m.rt, fkey->rt_kind, 8); m.gen = key_gen; m.prog = p;
    }
    return p;
}

// SwitchRecomp: a program's geometry stage (code at the NVN stage's start: a 0x30-byte wrapper, then the SPH and the instructions)
static void prog_set_gs(Prog *p, uint64_t addr, const uint8_t *code, size_t n) {
    p->code_gs = addr; p->gs_hash = 0xcbf29ce484222325ull;
    if (n <= 0x30) return;
    p->gcode_n = n - 0x30; p->gcode = malloc(p->gcode_n); memcpy(p->gcode, code + 0x30, p->gcode_n);
    for (size_t i = 0; i < p->gcode_n; i++) { p->gs_hash ^= p->gcode[i]; p->gs_hash *= 0x100000001B3ull; }
}
static inline uint64_t prep_vs_id(uint64_t vh, uint64_t gh) { return gh ? vh ^ (gh * 0x9E3779B97F4A7C15ull) : vh; }  // (the same shaders with and without culling are different programs)
static Prog *get_program_(NvnProgram *np, ShaderKey *vkey, ShaderKey *fkey) {
    if (!(np->stage_mask & 1) || !(np->stage_mask & 2)) return NULL;
    uint64_t h = 0xcbf29ce484222325ull;
    for (int i = 0; i < 2; i++) { uint64_t a = np->stages[i].code_addr; for (int k = 0; k < 8; k++) { h ^= (a >> (k * 8)) & 0xFF; h *= 0x100000001B3ull; } }
    { uint64_t a = np->stage_mask & 4 ? np->stages[2].code_addr : 0; for (int k = 0; k < 8; k++) { h ^= (a >> (k * 8)) & 0xFF; h *= 0x100000001B3ull; } }
    const uint8_t *vb = (const uint8_t *)vkey;
    for (size_t i = 0; i < sizeof *vkey; i++) { h ^= vb[i]; h *= 0x100000001B3ull; }
    for (int i = 0; i < 8; i++) { h ^= fkey->rt_kind[i]; h *= 0x100000001B3ull; }
    const uint32_t formats[3]={fkey->buffer_targets,fkey->buffer_uint,fkey->buffer_sint};
    const uint8_t* fmt_bytes=(const uint8_t*)formats;
    for(size_t i=0;i<sizeof formats;i++){h^=fmt_bytes[i];h*=0x100000001B3ull;}
    if (!h) h = 1;
    uint32_t slot = (uint32_t)(h ^ (h >> 31)) & (PROG_TAB - 1);
    while (prog_tab[slot].key && prog_tab[slot].key != h) slot = (slot + 1) & (PROG_TAB - 1);
    if (prog_tab[slot].key) {
        prog_fp_check(prog_tab[slot].prog, np);
        return prog_tab[slot].prog;
    }
    {   // prepared before the game (the same code and keys)
        uint64_t vh = shader_stage_hash(&np->stages[0]), fh = shader_stage_hash(&np->stages[1]);
        uint64_t gh = np->stage_mask & 4 ? shader_stage_hash(&np->stages[2]) : 0;
        uint64_t ck = prog_content_key(prep_vs_id(vh, gh), fh, vkey, fkey);
        Prog *pp = vh && fh && prep_progs_n && (gh || !(np->stage_mask & 4)) ? PREP_GET(prep_progs, ck) : NULL;
        if (pp) {
            prog_tab[slot].key = h;
            prog_tab[slot].prog = pp;
            prog_fp_check(pp, np);
            return pp;
        }
        shader_first_visit("program", vh, fh, ck);
    }
    Prog *p = calloc(1, sizeof *p);
    prog_fp_check(p, np);  // (takes the fingerprint)
    prog_tab[slot].key = h;
    prog_tab[slot].prog = p;
    for (int i = 0; i < 2; i++) {
        p->code[i] = np->stages[i].code_addr;
        p->cmax[i] = np->stages[i].const_offset ? np->stages[i].const_offset : 0x10000;
    }
    p->vkey = *vkey;
    p->fkey = *fkey;
    if ((np->stage_mask & 4) && !getenv("SWR_LAS_CPU_GS")) {  // (NVN's stage code: a 0x30-byte wrapper, then the SPH and the instructions)
        NvnShaderStage *g = &np->stages[2];
        prog_set_gs(p, g->code_addr, (const uint8_t *)swr_las_pointer(g->code_addr), g->const_offset ? g->const_offset : 0x10000);
    }
    run_translate(translate_program, p);
    return p;
}

// ================================================================== vertex formats / fixed function tables
static int attr_kind(uint32_t fmt) {
    switch (fmt) {
    case 0x03: case 0x08: case 0x0B: case 0x0F: case 0x14: case 0x17: case 0x1B: case 0x20: case 0x23:
    case 0x27: case 0x2C: case 0x2F: case 0x3E:
        return 2;
    case 0x04: case 0x09: case 0x0C: case 0x10: case 0x15: case 0x18: case 0x1C: case 0x21: case 0x24:
    case 0x28: case 0x2D: case 0x30:
        return 1;
    // (SwitchRecomp) 32-bit integer-to-float (Vulkan has no 32-bit SCALED formats): read as integers, the shader
    // converts them (shader.h attr_kind 3 signed, 4 unsigned)
    case 0x56: case 0x5C: case 0x62: case 0x68:
        return 3;
    case 0x55: case 0x5B: case 0x61: case 0x67:
        return 4;
    default: return 0;
    }
}

static VkFormat vertex_format(uint32_t f) {
    switch (f) {
    case 0x01: return VK_FORMAT_R8_UNORM;
    case 0x02: return VK_FORMAT_R8_SNORM;
    case 0x03: return VK_FORMAT_R8_UINT;
    case 0x04: return VK_FORMAT_R8_SINT;
    case 0x05: return VK_FORMAT_R16_SFLOAT;
    case 0x06: return VK_FORMAT_R16_UNORM;
    case 0x07: return VK_FORMAT_R16_SNORM;
    case 0x08: return VK_FORMAT_R16_UINT;
    case 0x09: return VK_FORMAT_R16_SINT;
    case 0x0A: return VK_FORMAT_R32_SFLOAT;
    case 0x0B: return VK_FORMAT_R32_UINT;
    case 0x0C: return VK_FORMAT_R32_SINT;
    case 0x0D: return VK_FORMAT_R8G8_UNORM;
    case 0x0E: return VK_FORMAT_R8G8_SNORM;
    case 0x0F: return VK_FORMAT_R8G8_UINT;
    case 0x10: return VK_FORMAT_R8G8_SINT;
    case 0x11: return VK_FORMAT_R16G16_SFLOAT;
    case 0x12: return VK_FORMAT_R16G16_UNORM;
    case 0x13: return VK_FORMAT_R16G16_SNORM;
    case 0x14: return VK_FORMAT_R16G16_UINT;
    case 0x15: return VK_FORMAT_R16G16_SINT;
    case 0x16: return VK_FORMAT_R32G32_SFLOAT;
    case 0x17: return VK_FORMAT_R32G32_UINT;
    case 0x18: return VK_FORMAT_R32G32_SINT;
    case 0x19: return VK_FORMAT_R8G8B8_UNORM;
    case 0x1A: return VK_FORMAT_R8G8B8_SNORM;
    case 0x1B: return VK_FORMAT_R8G8B8_UINT;
    case 0x1C: return VK_FORMAT_R8G8B8_SINT;
    case 0x1D: return VK_FORMAT_R16G16B16_SFLOAT;
    case 0x1E: return VK_FORMAT_R16G16B16_UNORM;
    case 0x1F: return VK_FORMAT_R16G16B16_SNORM;
    case 0x20: return VK_FORMAT_R16G16B16_UINT;
    case 0x21: return VK_FORMAT_R16G16B16_SINT;
    case 0x22: return VK_FORMAT_R32G32B32_SFLOAT;
    case 0x23: return VK_FORMAT_R32G32B32_UINT;
    case 0x24: return VK_FORMAT_R32G32B32_SINT;
    case 0x25: return VK_FORMAT_R8G8B8A8_UNORM;
    case 0x26: return VK_FORMAT_R8G8B8A8_SNORM;
    case 0x27: return VK_FORMAT_R8G8B8A8_UINT;
    case 0x28: return VK_FORMAT_R8G8B8A8_SINT;
    case 0x29: return VK_FORMAT_R16G16B16A16_SFLOAT;
    case 0x2A: return VK_FORMAT_R16G16B16A16_UNORM;
    case 0x2B: return VK_FORMAT_R16G16B16A16_SNORM;
    case 0x2C: return VK_FORMAT_R16G16B16A16_UINT;
    case 0x2D: return VK_FORMAT_R16G16B16A16_SINT;
    case 0x2E: return VK_FORMAT_R32G32B32A32_SFLOAT;
    case 0x2F: return VK_FORMAT_R32G32B32A32_UINT;
    case 0x30: return VK_FORMAT_R32G32B32A32_SINT;
    case 0x3D: return VK_FORMAT_A2B10G10R10_UNORM_PACK32;
    case 0x3E: return VK_FORMAT_A2B10G10R10_UINT_PACK32;
    case 0x69: return VK_FORMAT_A2B10G10R10_SNORM_PACK32;
    case 0x6A: return VK_FORMAT_A2B10G10R10_SINT_PACK32;
    case 0x3F: return VK_FORMAT_B10G11R11_UFLOAT_PACK32;
    case 0x40: return VK_FORMAT_E5B9G9R9_UFLOAT_PACK32;
    // (SwitchRecomp) NVN's integer-to-float vertex formats (UI2F / I2F: 0x51-0x68 in pairs, 0x6B-0x6C): the integer
    // value as a float, Vulkan's USCALED / SSCALED. They fell to the RGBA32F default (16 bytes read as floats: a
    // garbage input - the corners of MUA3's effect ribbons flung across the screen as wedges), 0x51 to R8_UINT.
    case 0x51: return VK_FORMAT_R8_USCALED;
    case 0x52: return VK_FORMAT_R8_SSCALED;
    case 0x53: return VK_FORMAT_R16_USCALED;
    case 0x54: return VK_FORMAT_R16_SSCALED;
    case 0x57: return VK_FORMAT_R8G8_USCALED;
    case 0x58: return VK_FORMAT_R8G8_SSCALED;
    case 0x59: return VK_FORMAT_R16G16_USCALED;
    case 0x5A: return VK_FORMAT_R16G16_SSCALED;
    case 0x5D: return VK_FORMAT_R8G8B8_USCALED;
    case 0x5E: return VK_FORMAT_R8G8B8_SSCALED;
    case 0x5F: return VK_FORMAT_R16G16B16_USCALED;
    case 0x60: return VK_FORMAT_R16G16B16_SSCALED;
    case 0x63: return VK_FORMAT_R8G8B8A8_USCALED;
    case 0x64: return VK_FORMAT_R8G8B8A8_SSCALED;
    case 0x65: return VK_FORMAT_R16G16B16A16_USCALED;
    case 0x66: return VK_FORMAT_R16G16B16A16_SSCALED;
    case 0x55: return VK_FORMAT_R32_UINT;   // (32-bit: integers, converted in the shader - attr_kind 4 / 3)
    case 0x56: return VK_FORMAT_R32_SINT;
    case 0x5B: return VK_FORMAT_R32G32_UINT;
    case 0x5C: return VK_FORMAT_R32G32_SINT;
    case 0x61: return VK_FORMAT_R32G32B32_UINT;
    case 0x62: return VK_FORMAT_R32G32B32_SINT;
    case 0x67: return VK_FORMAT_R32G32B32A32_UINT;
    case 0x68: return VK_FORMAT_R32G32B32A32_SINT;
    case 0x6B: return VK_FORMAT_A2B10G10R10_USCALED_PACK32;
    case 0x6C: return VK_FORMAT_A2B10G10R10_SSCALED_PACK32;
    default: {
        static uint8_t told[256];
        if (!told[f & 0xFF]++) LOG("[vk] vertex format %#x not mapped: read as RGBA32F\n", f);
        return VK_FORMAT_R32G32B32A32_SFLOAT;
    }
    }
}

// 3-component 8/16-bit vertex formats aren't universally supported: read 4 components instead.
static VkFormat vertex_format_supported(VkFormat f) {
    static uint8_t known[256];  // 1 ok, 2 not
    uint32_t i = f < 256 ? f : 0;
    if (!known[i]) {
        VkFormatProperties p;
        vkGetPhysicalDeviceFormatProperties(g_vk.phys, f, &p);
        known[i] = (p.bufferFeatures & VK_FORMAT_FEATURE_VERTEX_BUFFER_BIT) ? 1 : 2;
    }
    if (known[i] == 1) return f;
    { static uint8_t told[256]; if (!told[i]++) LOG("[vk] vertex format %d unsupported: read as 4 components\n", f); }
    switch (f) {
    case VK_FORMAT_R8G8B8_UNORM: return VK_FORMAT_R8G8B8A8_UNORM;
    case VK_FORMAT_R8G8B8_SNORM: return VK_FORMAT_R8G8B8A8_SNORM;
    case VK_FORMAT_R8G8B8_UINT: return VK_FORMAT_R8G8B8A8_UINT;
    case VK_FORMAT_R8G8B8_SINT: return VK_FORMAT_R8G8B8A8_SINT;
    case VK_FORMAT_R16G16B16_SFLOAT: return VK_FORMAT_R16G16B16A16_SFLOAT;
    case VK_FORMAT_R16G16B16_UNORM: return VK_FORMAT_R16G16B16A16_UNORM;
    case VK_FORMAT_R16G16B16_SNORM: return VK_FORMAT_R16G16B16A16_SNORM;
    case VK_FORMAT_R16G16B16_UINT: return VK_FORMAT_R16G16B16A16_UINT;
    case VK_FORMAT_R16G16B16_SINT: return VK_FORMAT_R16G16B16A16_SINT;
    case VK_FORMAT_R8G8B8_USCALED: return VK_FORMAT_R8G8B8A8_USCALED;
    case VK_FORMAT_R8G8B8_SSCALED: return VK_FORMAT_R8G8B8A8_SSCALED;
    case VK_FORMAT_R16G16B16_USCALED: return VK_FORMAT_R16G16B16A16_USCALED;
    case VK_FORMAT_R16G16B16_SSCALED: return VK_FORMAT_R16G16B16A16_SSCALED;
    default: return VK_FORMAT_R32G32B32A32_SFLOAT;
    }
}

static VkBlendFactor blend_factor(uint8_t f) {
    switch (f) {
    case 1: return VK_BLEND_FACTOR_ZERO;
    case 2: return VK_BLEND_FACTOR_ONE;
    case 3: return VK_BLEND_FACTOR_SRC_COLOR;
    case 4: return VK_BLEND_FACTOR_ONE_MINUS_SRC_COLOR;
    case 5: return VK_BLEND_FACTOR_SRC_ALPHA;
    case 6: return VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
    case 7: return VK_BLEND_FACTOR_DST_ALPHA;
    case 8: return VK_BLEND_FACTOR_ONE_MINUS_DST_ALPHA;
    case 9: return VK_BLEND_FACTOR_DST_COLOR;
    case 10: return VK_BLEND_FACTOR_ONE_MINUS_DST_COLOR;
    case 11: return VK_BLEND_FACTOR_SRC_ALPHA_SATURATE;
    case 0x10: return VK_BLEND_FACTOR_SRC1_COLOR;
    case 0x11: return VK_BLEND_FACTOR_ONE_MINUS_SRC1_COLOR;
    case 0x12: return VK_BLEND_FACTOR_SRC1_ALPHA;
    case 0x13: return VK_BLEND_FACTOR_ONE_MINUS_SRC1_ALPHA;
    case 0x61: return VK_BLEND_FACTOR_CONSTANT_COLOR;
    case 0x62: return VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_COLOR;
    case 0x63: return VK_BLEND_FACTOR_CONSTANT_ALPHA;
    case 0x64: return VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_ALPHA;
    default: {
        static uint8_t warned[256];
        if (!warned[f]++) LOG("[vk] unknown blend factor %#x\n", f);
        return VK_BLEND_FACTOR_ONE;
    }
    }
}

static VkBlendOp blend_op(uint8_t e) {
    switch (e) {
    case 2: return VK_BLEND_OP_SUBTRACT;
    case 3: return VK_BLEND_OP_REVERSE_SUBTRACT;
    case 4: return VK_BLEND_OP_MIN;
    case 5: return VK_BLEND_OP_MAX;
    default: return VK_BLEND_OP_ADD;
    }
}

static VkCompareOp compare_fn(uint8_t f) {
    switch (f) {
    case 1: return VK_COMPARE_OP_NEVER;
    case 2: return VK_COMPARE_OP_LESS;
    case 3: return VK_COMPARE_OP_EQUAL;
    case 4: return VK_COMPARE_OP_LESS_OR_EQUAL;
    case 5: return VK_COMPARE_OP_GREATER;
    case 6: return VK_COMPARE_OP_NOT_EQUAL;
    case 7: return VK_COMPARE_OP_GREATER_OR_EQUAL;
    default: return VK_COMPARE_OP_ALWAYS;
    }
}

static VkStencilOp stencil_op(uint8_t o) {
    switch (o) {
    case 2: return VK_STENCIL_OP_ZERO;
    case 3: return VK_STENCIL_OP_REPLACE;
    case 4: return VK_STENCIL_OP_INCREMENT_AND_CLAMP;
    case 5: return VK_STENCIL_OP_DECREMENT_AND_CLAMP;
    case 6: return VK_STENCIL_OP_INVERT;
    case 7: return VK_STENCIL_OP_INCREMENT_AND_WRAP;
    case 8: return VK_STENCIL_OP_DECREMENT_AND_WRAP;
    default: return VK_STENCIL_OP_KEEP;
    }
}

static int rt_kind(uint32_t f) {
    switch (f) {
    case 0x03: case 0x08: case 0x0B: case 0x0F: case 0x14: case 0x17: case 0x27: case 0x2C: case 0x2F: case 0x3E: return 2;
    case 0x04: case 0x09: case 0x0C: case 0x10: case 0x15: case 0x18: case 0x28: case 0x2D: case 0x30: return 1;
    default: return 0;
    }
}

// SwitchRecomp: the buffer-texture bits of a key, kept to the handle slots the shader's 1D fetches read (ShaderInfo
// bt_used). The rest of the 32 slots hold whatever the game left bound - in big fights a new pattern almost every draw,
// each a new program / compute variant to translate and build while its draws are skipped (the world vanished in
// team attacks: 2500 builds in 4 s, 527 variants of one compute shader in the recorded list). Masks are learned from
// translations: by code address in this run, by content hash from the boot preparation. Unknown yet: all 32 slots, as
// before. SWR_LAS_BT_ALL=1: always all slots.
static pthread_mutex_t bt_lock = PTHREAD_MUTEX_INITIALIZER;
#define BT_TAB 16384
static struct { uint64_t addr, hash; uint32_t mask; uint8_t state; } bt_addr[BT_TAB];  // state 1 pending (hash), 2 known
static struct { uint64_t hash; uint32_t mask; } bt_hash[BT_TAB];
static int bt_all = -1;
static void bt_note_hash(uint64_t h, uint32_t mask) {
    if (!h) return;
    pthread_mutex_lock(&bt_lock);
    for (uint32_t j = (uint32_t)(h ^ (h >> 29)) & (BT_TAB - 1), n = 0; n < BT_TAB; j = (j + 1) & (BT_TAB - 1), n++)
        if (!bt_hash[j].hash || bt_hash[j].hash == h) { bt_hash[j].hash = h; bt_hash[j].mask = mask; break; }
    pthread_mutex_unlock(&bt_lock);
}
static void bt_note_addr(uint64_t a, uint32_t mask) {
    if (!a) return;
    pthread_mutex_lock(&bt_lock);
    for (uint32_t j = (uint32_t)(a >> 4 ^ a >> 17) & (BT_TAB - 1), n = 0; n < BT_TAB; j = (j + 1) & (BT_TAB - 1), n++)
        if (!bt_addr[j].addr || bt_addr[j].addr == a) { bt_addr[j].addr = a; bt_addr[j].mask = mask; bt_addr[j].state = 2; break; }
    pthread_mutex_unlock(&bt_lock);
}
static void bt_reset(void) { pthread_mutex_lock(&bt_lock); memset(bt_addr, 0, sizeof bt_addr); pthread_mutex_unlock(&bt_lock); }
static uint32_t bt_mask(const NvnShaderStage *s) {
    if (bt_all < 0) bt_all = getenv("SWR_LAS_BT_ALL") != NULL;
    if (bt_all || !s || !s->code_addr) return ~0u;
    uint64_t a = s->code_addr, h = 0;
    uint32_t j = (uint32_t)(a >> 4 ^ a >> 17) & (BT_TAB - 1), n = 0;
    pthread_mutex_lock(&bt_lock);
    for (; n < BT_TAB && bt_addr[j].addr && bt_addr[j].addr != a; j = (j + 1) & (BT_TAB - 1), n++) {}
    if (n == BT_TAB) { pthread_mutex_unlock(&bt_lock); return ~0u; }
    if (bt_addr[j].addr == a && bt_addr[j].state == 2) { uint32_t m = bt_addr[j].mask; pthread_mutex_unlock(&bt_lock); return m; }
    bool have = bt_addr[j].addr == a;
    h = have ? bt_addr[j].hash : 0;
    pthread_mutex_unlock(&bt_lock);
    if (!have) h = shader_stage_hash(s);  // (once per address: the whole code)
    uint32_t m = ~0u; bool found = false;
    if (h) {
        pthread_mutex_lock(&bt_lock);
        for (uint32_t k = (uint32_t)(h ^ (h >> 29)) & (BT_TAB - 1), c = 0; c < BT_TAB && bt_hash[k].hash; k = (k + 1) & (BT_TAB - 1), c++)
            if (bt_hash[k].hash == h) { m = bt_hash[k].mask; found = true; break; }
        pthread_mutex_unlock(&bt_lock);
    }
    pthread_mutex_lock(&bt_lock);
    for (j = (uint32_t)(a >> 4 ^ a >> 17) & (BT_TAB - 1), n = 0; n < BT_TAB; j = (j + 1) & (BT_TAB - 1), n++)
        if (!bt_addr[j].addr || bt_addr[j].addr == a) {
            if (bt_addr[j].state != 2) { bt_addr[j].addr = a; bt_addr[j].hash = h; bt_addr[j].mask = m; bt_addr[j].state = found ? 2 : 1; }
            else m = bt_addr[j].mask;
            break;
        }
    pthread_mutex_unlock(&bt_lock);
    return m;
}
static void buffer_texture_key(ShaderKey* key,int stage,const NvnShaderStage* code){
    if(!st.tpool)return;
    uint32_t m=bt_mask(code);
    for(int slot=0;slot<32;slot++){
        if(!(m&(1u<<slot)))continue;
        uint64_t h=st.tex[stage][slot];uint32_t tic=h&0xfffff;
        if(!h || tic>=(uint32_t)st.tpool->count)continue;
        NvnTexEntry* e=&((NvnTexEntry*)st.tpool->entries)[tic];NvnTexture* t=e->tex;
        if(!t || t->target!=10)continue;
        uint32_t bit=1u<<slot;key->buffer_targets|=bit;
        uint32_t format=e->has_view && (e->view.setmask&4)?e->view.format:t->format;
        int kind=rt_kind(format);if(kind==2)key->buffer_uint|=bit;else if(kind==1)key->buffer_sint|=bit;
    }
}

// ================================================================== graphics pipelines
// Everything a pipeline bakes in, captured by value so it can be built on a worker thread.
#define ZERO_BINDING 16
typedef struct {
    Prog *prog;
    VkFormat color[8], depth, stencil;
    uint32_t ncolor, samples;
    uint32_t attr_fmt[32], attr_off[32], attr_bind[32];
    uint32_t attr_mask;
    uint32_t stride[17], divisor[17], used_streams;
    uint8_t blend[8][8];
    uint8_t blend_on, a2c, topo_class, poly_fill;
    uint32_t write_mask[8];
} PipeKey;

typedef struct { PipeKey k; uint64_t hash; VkPipeline pipe; _Atomic int state; } Pipe;  // state: 0 building, 1 ready, 2 failed
// (record.c, at the bind) the pipeline of a Pipe: NULL while it builds (wait: sleeps until it is done) or failed
static VkPipeline pipe_resolve(void *obj, bool wait) {
    Pipe *pp = obj;
    int st_;
    while ((st_ = atomic_load(&pp->state)) == 0) {
        if (!wait) return VK_NULL_HANDLE;
        if (build_budgeted()) {  // (front of the queue; wait at most the budget, then its draws are dropped this time)
            static int64_t budget = -1;
            if (budget < 0) budget = (int64_t)(atof(getenv("LARECOMP_BUILD_WAIT_MS")) * 1000000);
            promote_build(pp);
            uint64_t t0 = SDL_GetTicksNS();
            while (atomic_load(&pp->state) == 0 && (int64_t)(SDL_GetTicksNS() - t0) < budget) { struct timespec ts = {0, 200000}; nanosleep(&ts, NULL); }
            st_ = atomic_load(&pp->state);
            return st_ == 1 ? pp->pipe : VK_NULL_HANDLE;
        }
        if (steal_build(pp)) continue;  // (still queued: build it here, on the recorder)
        struct timespec ts = {0, 200000};
        nanosleep(&ts, NULL);
    }
    return st_ == 1 ? pp->pipe : VK_NULL_HANDLE;
}
// (key memo, see get_program) everything pipe_key_fill reads besides the program: the pass's formats and the PipeIn.
// One per program (draws often alternate between a few programs): the last pipeline that program drew with.
struct PipeMemo {
    uint32_t gen, ncolor, samples, channel_mask;
    int nattrib, nstream;
    VkFormat color[8], depth, stencil;
    uint32_t attrib[16], stream[16][2], rt_fmt[8];
    uint8_t blend[8][8], blend_on, a2c, cls, poly_fill;
    Pipe *pp;
    VtxLayout vl;  // the layout pipe_key_fill made from these inputs (dynamic vertex input leaves it out of pp's key)
};
#define PIPE_TAB 8192
static struct { uint64_t key; Pipe *pipe; } pipe_tab[PIPE_TAB];

// 8 bytes a step (PipeKey is ~700 bytes, hashed per draw); in-memory tables only - hmix values are compared with
// stored constants (fragment-shader hashes) and must not change.
static uint64_t hash_words(uint64_t h, const void *p, size_t n) {
    const uint8_t *b = p;
    for (; n >= 8; n -= 8, b += 8) { uint64_t w; memcpy(&w, b, 8); h = (h ^ w) * 0x9E3779B97F4A7C15ull; h ^= h >> 29; }
    for (; n; n--, b++) { h = (h ^ *b) * 0x100000001B3ull; }
    return h ^ (h >> 32);
}

static uint64_t hmix(uint64_t h, const void *p, size_t n) {
    const uint8_t *b = p;
    for (size_t i = 0; i < n; i++) { h ^= b[i]; h *= 0x100000001B3ull; }
    return h;
}

static VkPrimitiveTopology topo_class_base(uint8_t c) {
    return c == 0 ? VK_PRIMITIVE_TOPOLOGY_POINT_LIST : c == 1 ? VK_PRIMITIVE_TOPOLOGY_LINE_LIST : VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
}

// What a pipeline is built from, besides its program and the pass's attachment formats: the draw's state (draw_) or a
// variant record (renderer_prepare)
typedef struct {
    const uint32_t *attrib; int nattrib;
    const uint32_t (*stream)[2]; int nstream;
    const uint32_t *rt_fmt;         // color target texture formats (0: none)
    uint32_t channel_mask;
    uint8_t blend_on;               // color state blend enables
    const uint8_t (*blend)[8];
    uint8_t a2c, topo_class, poly_fill;
} PipeIn;

// vl (optional): the vertex layout, also when the key leaves it out (dynamic vertex input)
static void pipe_key_fill(PipeKey *k, Prog *pr, const PipeIn *in, const VkFormat color[8], uint32_t ncolor, VkFormat depth,
                          VkFormat stencil, uint32_t samples, VtxLayout *vl) {
    memset(k, 0, sizeof *k);
    k->prog = pr;
    k->ncolor = ncolor;
    // (only the pass's own slots: begin_pass leaves the slots past them as the last pass with more targets set them -
    // a depth-only pass's key carried the previous pass's color formats, so prepared pipelines never matched it)
    for (uint32_t i = 0; i < ncolor && i < 8; i++) k->color[i] = color[i];
    k->depth = depth;
    k->stencil = stencil;
    k->samples = samples;
    VtxLayout l_, *l = vl ? vl : &l_;
    memset(l, 0, sizeof *l);
    for (int i = 0; i < 32; i++) {
        if (!(pr->vi->attr_mask & (1u << i))) continue;
        l->attr_mask |= 1u << i;
        uint32_t a = i < in->nattrib ? in->attrib[i] : 0x2E;
        uint32_t fmt = a & 0xFF, stream = (a >> 8) & 0x1F, off = a >> 13;
        if (i >= in->nattrib || fmt == 0 || stream >= 16) {  // unbound attribute: (0, 0, 0, 1) from a constant stream
            l->attr_fmt[i] = VK_FORMAT_R32G32B32A32_SFLOAT;
            l->attr_bind[i] = ZERO_BINDING;
            l->used_streams |= 1u << ZERO_BINDING;
            continue;
        }
        l->attr_fmt[i] = vertex_format_supported(vertex_format(fmt));
        l->attr_off[i] = off;
        l->attr_bind[i] = stream;
        l->used_streams |= 1u << stream;
    }
    for (int s = 0; s < 16; s++) {
        if (!(l->used_streams & (1u << s))) continue;
        l->stride[s] = s < in->nstream ? in->stream[s][0] : 0;
        l->divisor[s] = s < in->nstream && l->stride[s] ? in->stream[s][1] : 0;
        if (l->divisor[s] > 1 && !g_vk.divisor) l->divisor[s] = 1;
    }
    k->attr_mask = l->attr_mask;  // (the program's: the same with either path)
    if (!g_vk.vids) {             // the layout is part of the pipeline
        memcpy(k->attr_fmt, l->attr_fmt, sizeof k->attr_fmt);
        memcpy(k->attr_off, l->attr_off, sizeof k->attr_off);
        memcpy(k->attr_bind, l->attr_bind, sizeof k->attr_bind);
        memcpy(k->stride, l->stride, sizeof k->stride);
        memcpy(k->divisor, l->divisor, sizeof k->divisor);
        k->used_streams = l->used_streams;
    }
    for (uint32_t i = 0; i < k->ncolor && i < 8; i++) {
        if (!in->rt_fmt[i] || k->color[i] == VK_FORMAT_UNDEFINED) continue;
        // Targets the fragment shader doesn't output keep their contents on Metal, but are undefined in Vulkan
        // (NVIDIA writes black): mask them. Foliage depth pre-passes left black silhouettes (user 2026-10-08).
        k->write_mask[i] = ((pr->fi->out_mask >> (i * 4)) & 0xF) ? (in->channel_mask >> (i * 4)) & 0xF : 0;
        if (((in->blend_on >> i) & 1) && !rt_kind(in->rt_fmt[i])) {
            k->blend_on |= (uint8_t)(1u << i);
            memcpy(k->blend[i], in->blend[i], 8);
        }
    }
    k->a2c = in->a2c;
    k->topo_class = in->topo_class;
    k->poly_fill = in->poly_fill;
}

// A pipeline's create info from its key (the structures point into each other and into the key: filled in place)
typedef struct {
    VkPipelineShaderStageCreateInfo stages[3];
    VkVertexInputAttributeDescription va[32];
    VkVertexInputBindingDescription vb[17];
    VkVertexInputBindingDivisorDescriptionEXT vd[17];
    VkPipelineVertexInputDivisorStateCreateInfoEXT dvi;
    VkPipelineVertexInputStateCreateInfo vi;
    VkPipelineInputAssemblyStateCreateInfo ia;
    VkPipelineViewportStateCreateInfo vs;
    VkPipelineRasterizationStateCreateInfo rs;
    VkPipelineRasterizationProvokingVertexStateCreateInfoEXT pv;  // (SwitchRecomp) last vertex, as NVN
    VkPipelineMultisampleStateCreateInfo ms;
    VkPipelineDepthStencilStateCreateInfo ds;
    VkPipelineColorBlendAttachmentState cba[8];
    VkPipelineColorBlendStateCreateInfo cb;
    VkDynamicState dyn[NDYN + 1];  // (+ the vertex layout with dynamic vertex input: draw_ sets it)
    VkPipelineDynamicStateCreateInfo dy;
    VkPipelineRenderingCreateInfo ri;
    VkGraphicsPipelineCreateInfo pi;
} PipeCI;

static void pipe_ci_fill(PipeCI *c, const PipeKey *k) {
    memset(c, 0, sizeof *c);
    if (k->prog->gs) c->stages[2] = (VkPipelineShaderStageCreateInfo){.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
        .stage = VK_SHADER_STAGE_GEOMETRY_BIT, .module = k->prog->gs, .pName = "main"};
    c->stages[0] = (VkPipelineShaderStageCreateInfo){.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
        .stage = VK_SHADER_STAGE_VERTEX_BIT, .module = k->prog->vs, .pName = "main"};
    c->stages[1] = (VkPipelineShaderStageCreateInfo){.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
        .stage = VK_SHADER_STAGE_FRAGMENT_BIT, .module = k->a2c && k->prog->fs_late ? k->prog->fs_late : k->prog->fs, .pName = "main"};
    uint32_t na = 0, nb = 0, nd = 0;
    for (int i = 0; i < 32; i++)
        if (k->attr_mask & (1u << i)) c->va[na++] = (VkVertexInputAttributeDescription){(uint32_t)i, k->attr_bind[i], k->attr_fmt[i], k->attr_off[i]};
    for (uint32_t s = 0; s < 17; s++) {
        if (!(k->used_streams & (1u << s))) continue;
        bool inst = k->divisor[s] != 0;
        c->vb[nb++] = (VkVertexInputBindingDescription){s, k->stride[s], inst ? VK_VERTEX_INPUT_RATE_INSTANCE : VK_VERTEX_INPUT_RATE_VERTEX};
        if (inst && k->divisor[s] > 1 && g_vk.divisor) c->vd[nd++] = (VkVertexInputBindingDivisorDescriptionEXT){s, k->divisor[s]};
    }
    c->dvi = (VkPipelineVertexInputDivisorStateCreateInfoEXT){.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_DIVISOR_STATE_CREATE_INFO_EXT,
                                                              .vertexBindingDivisorCount = nd, .pVertexBindingDivisors = c->vd};
    c->vi = (VkPipelineVertexInputStateCreateInfo){.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO, .pNext = nd ? &c->dvi : NULL,
                                                   .vertexBindingDescriptionCount = nb, .pVertexBindingDescriptions = c->vb,
                                                   .vertexAttributeDescriptionCount = na, .pVertexAttributeDescriptions = c->va};
    c->ia = (VkPipelineInputAssemblyStateCreateInfo){.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,
                                                     .topology = topo_class_base(k->topo_class)};
    c->vs = (VkPipelineViewportStateCreateInfo){.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO, .viewportCount = 1, .scissorCount = 1};
    c->rs = (VkPipelineRasterizationStateCreateInfo){.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO,
                                                     .polygonMode = k->poly_fill ? VK_POLYGON_MODE_FILL : VK_POLYGON_MODE_LINE, .lineWidth = 1};
    if (g_vk.provoking_last) {
        c->pv = (VkPipelineRasterizationProvokingVertexStateCreateInfoEXT){
            .sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_PROVOKING_VERTEX_STATE_CREATE_INFO_EXT,
            .provokingVertexMode = VK_PROVOKING_VERTEX_MODE_LAST_VERTEX_EXT};
        c->rs.pNext = &c->pv;
    }
    c->ms = (VkPipelineMultisampleStateCreateInfo){.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO,
                                                   .rasterizationSamples = (VkSampleCountFlagBits)k->samples, .alphaToCoverageEnable = k->a2c};
    c->ds = (VkPipelineDepthStencilStateCreateInfo){.sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
    for (uint32_t i = 0; i < k->ncolor; i++) {
        c->cba[i].colorWriteMask = k->write_mask[i];
        if ((k->blend_on >> i) & 1) {
            const uint8_t *b = k->blend[i];
            c->cba[i].blendEnable = VK_TRUE;
            c->cba[i].srcColorBlendFactor = blend_factor(b[1]);
            c->cba[i].dstColorBlendFactor = blend_factor(b[2]);
            c->cba[i].srcAlphaBlendFactor = blend_factor(b[3]);
            c->cba[i].dstAlphaBlendFactor = blend_factor(b[4]);
            c->cba[i].colorBlendOp = blend_op(b[5]);
            c->cba[i].alphaBlendOp = blend_op(b[6]);
        }
    }
    c->cb = (VkPipelineColorBlendStateCreateInfo){.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO,
                                                  .attachmentCount = k->ncolor, .pAttachments = c->cba};
    memcpy(c->dyn, DYN, sizeof DYN);
    if (g_vk.vids) c->dyn[NDYN] = VK_DYNAMIC_STATE_VERTEX_INPUT_EXT;
    c->dy = (VkPipelineDynamicStateCreateInfo){.sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO,
                                               .dynamicStateCount = NDYN + g_vk.vids, .pDynamicStates = c->dyn};
    c->ri = (VkPipelineRenderingCreateInfo){.sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO, .colorAttachmentCount = k->ncolor,
                                            .pColorAttachmentFormats = k->color, .depthAttachmentFormat = k->depth,
                                            .stencilAttachmentFormat = k->stencil};
    c->pi = (VkGraphicsPipelineCreateInfo){.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, .pNext = &c->ri, .stageCount = k->prog->gs ? 3 : 2,
                                           .pStages = c->stages, .pVertexInputState = g_vk.vids ? NULL : &c->vi,
                                           .pInputAssemblyState = &c->ia, .pViewportState = &c->vs, .pRasterizationState = &c->rs,
                                           .pMultisampleState = &c->ms, .pDepthStencilState = &c->ds, .pColorBlendState = &c->cb,
                                           .pDynamicState = &c->dy, .layout = k->prog->layout};
}

static VkPipeline gpl_link(Pipe *pp, bool optimized);
static void build_pipeline(void *arg) {
    Pipe *pp = arg;
    PipeKey *k = &pp->k;
    PipeCI c;
    pipe_ci_fill(&c, k);
    uint64_t t0 = SDL_GetTicksNS();
    int bs = build_begin("pipeline vs/fs", k->prog->code[0] ? k->prog->code[0] : k->prog->prep_vh,
                         k->prog->code[1] ? k->prog->code[1] : k->prog->prep_fh);
    VkResult r;
    if (g_vk.gpl) {  // (independent-set layouts: every graphics pipeline is linked from its libraries)
        pp->pipe = gpl_link(pp, true);
        r = pp->pipe ? VK_SUCCESS : VK_ERROR_INITIALIZATION_FAILED;
    } else {
        SLOW_FEEDBACK(c.pi);
        r = vkCreateGraphicsPipelines(g_vk.dev, g_vk.pcache, 1, &c.pi, NULL, &pp->pipe);
        SLOW_FEEDBACK_HIT();
    }
    build_end(bs);
    if (r != VK_SUCCESS) {
        static int n;
        if (n++ < 10) LOG("[vk] pipeline creation failed: %d\n", r);
    }
    atomic_fetch_add(&stat_compiles, 1);
    atomic_store(&pp->state, r == VK_SUCCESS ? 1 : 2);
    slow_build(t0, "pipeline vs/fs", k->prog->code[0], k->prog->code[1]);
}

// ---- SwitchRecomp: fast pipeline linking (g_vk.gpl, VK_EXT_graphics_pipeline_library; as the Astral Chain recomp).
// A pipeline is four library parts: vertex input, pre-rasterization (the vertex / geometry shaders), fragment shader
// and fragment output (formats, blend). The shader parts are the slow ones; the preparation (prep_pipeline) makes them
// for every recorded pipeline, kept here by what they are built from. A pipeline first met in play then links from
// parts that exist in ~1 ms (its new state is mostly the cheap output part) instead of a 20-150 ms full build that
// left its draws out for a frame or two (the hub's power-on camera pan: thousands of draws), and its fully optimized
// build runs on a preparation worker and takes its place when done.
static uint64_t stat_gpl_fast, stat_gpl_libs, stat_gpl_swaps;
#ifdef VK_EXT_graphics_pipeline_library
#define GPL_TAB 32768
static struct { uint64_t key; VkPipeline lib; } gpl_tab[GPL_TAB];
static pthread_mutex_t gpl_lock = PTHREAD_MUTEX_INITIALIZER;
static uint64_t gpl_key(int part, const PipeKey *k) {
    uint64_t h = 0xcbf29ce484222325ull ^ (uint64_t)(part + 1) * 0x9E3779B97F4A7C15ull;
    VkShaderModule fs = k->a2c && k->prog->fs_late ? k->prog->fs_late : k->prog->fs;
    switch (part) {
    case 0:
        h = hmix(h, &k->topo_class, 1);
        if (!g_vk.vids) {
            h = hmix(h, k->attr_fmt, sizeof k->attr_fmt); h = hmix(h, k->attr_off, sizeof k->attr_off);
            h = hmix(h, k->attr_bind, sizeof k->attr_bind); h = hmix(h, k->stride, sizeof k->stride);
            h = hmix(h, k->divisor, sizeof k->divisor); h = hmix(h, &k->used_streams, 4); h = hmix(h, &k->attr_mask, 4);
        }
        break;
    case 1:  // (by content: the same shader in two programs shares its library)
        h = hmix(h, &k->prog->spv_hash[0], 8); h = hmix(h, &k->prog->gs_hash, 8); h = hmix(h, &k->prog->set_hash[0], 8);
        h = hmix(h, &k->poly_fill, 1);
        break;
    case 2: {
        uint64_t sh = fs == k->prog->fs_late ? k->prog->spv_hash[2] : k->prog->spv_hash[1];
        h = hmix(h, &sh, 8); h = hmix(h, &k->prog->set_hash[1], 8); h = hmix(h, &k->samples, 4); h = hmix(h, &k->a2c, 1);
        break;
    }
    default:
        h = hmix(h, &k->ncolor, 4); h = hmix(h, k->color, sizeof k->color); h = hmix(h, &k->depth, 4); h = hmix(h, &k->stencil, 4);
        h = hmix(h, &k->samples, 4); h = hmix(h, &k->a2c, 1); h = hmix(h, &k->blend_on, 1); h = hmix(h, k->blend, sizeof k->blend);
        h = hmix(h, k->write_mask, sizeof k->write_mask);
        break;
    }
    return h ? h : 1;
}
static VkPipeline gpl_find(uint64_t key) {
    VkPipeline l = VK_NULL_HANDLE;
    pthread_mutex_lock(&gpl_lock);
    for (uint32_t i = (uint32_t)(key % GPL_TAB), n = 0; n < GPL_TAB && gpl_tab[i].key; n++, i = (i + 1) % GPL_TAB)
        if (gpl_tab[i].key == key) { l = gpl_tab[i].lib; break; }
    pthread_mutex_unlock(&gpl_lock);
    return l;
}
// the stored library for key (another worker may have made the same one meanwhile: that one is kept, l destroyed)
static VkPipeline gpl_put(uint64_t key, VkPipeline l) {
    VkPipeline kept = l;
    pthread_mutex_lock(&gpl_lock);
    uint32_t i = (uint32_t)(key % GPL_TAB), n = 0;
    for (; n < GPL_TAB && gpl_tab[i].key && gpl_tab[i].key != key; n++) i = (i + 1) % GPL_TAB;
    if (n < GPL_TAB) {
        if (gpl_tab[i].key == key) kept = gpl_tab[i].lib;
        else { gpl_tab[i].key = key; gpl_tab[i].lib = l; stat_gpl_libs++; }
    }
    pthread_mutex_unlock(&gpl_lock);
    if (kept != l) vkDestroyPipeline(g_vk.dev, l, NULL);
    return kept;
}
static VkPipeline gpl_lib(int part, const PipeKey *k, const PipeCI *c) {
    uint64_t key = gpl_key(part, k);
    VkPipeline l = gpl_find(key);
    if (l) return l;
    static const VkGraphicsPipelineLibraryFlagsEXT flag[4] = {
        VK_GRAPHICS_PIPELINE_LIBRARY_VERTEX_INPUT_INTERFACE_BIT_EXT, VK_GRAPHICS_PIPELINE_LIBRARY_PRE_RASTERIZATION_SHADERS_BIT_EXT,
        VK_GRAPHICS_PIPELINE_LIBRARY_FRAGMENT_SHADER_BIT_EXT, VK_GRAPHICS_PIPELINE_LIBRARY_FRAGMENT_OUTPUT_INTERFACE_BIT_EXT};
    // the shader parts get no attachment formats (they use only the view mask): the same library for every pass
    static const VkPipelineRenderingCreateInfo bare = {.sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO};
    VkGraphicsPipelineLibraryCreateInfoEXT li = {.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_LIBRARY_CREATE_INFO_EXT,
                                                 .pNext = (void *)(part == 1 || part == 2 ? &bare : &c->ri), .flags = flag[part]};
    VkGraphicsPipelineCreateInfo pi = {.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, .pNext = &li,
        .flags = VK_PIPELINE_CREATE_LIBRARY_BIT_KHR | VK_PIPELINE_CREATE_RETAIN_LINK_TIME_OPTIMIZATION_INFO_BIT_EXT, .pDynamicState = &c->dy};
    VkPipelineShaderStageCreateInfo pre[2] = {c->stages[0], c->stages[2]};
    switch (part) {
    case 0: pi.pVertexInputState = c->pi.pVertexInputState; pi.pInputAssemblyState = &c->ia; break;
    case 1: pi.stageCount = k->prog->gs ? 2 : 1; pi.pStages = pre; pi.pViewportState = &c->vs; pi.pRasterizationState = &c->rs;
            pi.layout = k->prog->lib_layout[0]; break;
    case 2: pi.stageCount = 1; pi.pStages = &c->stages[1]; pi.pDepthStencilState = &c->ds; pi.pMultisampleState = &c->ms;
            pi.layout = k->prog->lib_layout[1]; break;
    default: pi.pColorBlendState = &c->cb; pi.pMultisampleState = &c->ms; break;
    }
    VkResult r = vkCreateGraphicsPipelines(g_vk.dev, g_vk.pcache, 1, &pi, NULL, &l);
    if (r != VK_SUCCESS) {
        static int nf;
        if (nf++ < 10) LOG("[gpl] library part %d failed (%d)\n", part, r);
        return VK_NULL_HANDLE;
    }
    return gpl_put(key, l);
}
// (preparation) the shader parts of a recorded pipeline, for the links in play
static void gpl_warm(const PipeKey *k) {
    if (!g_vk.gpl) return;
    PipeCI c;
    pipe_ci_fill(&c, k);
    gpl_lib(1, k, &c);
    gpl_lib(2, k, &c);
}
// the pipeline linked from its four libraries: optimized (link-time optimization, as fast as a whole build) or fast
static VkPipeline gpl_link(Pipe *pp, bool optimized) {
    PipeCI c;
    pipe_ci_fill(&c, &pp->k);
    VkPipeline lib[4];
    for (int i = 0; i < 4; i++) if (!(lib[i] = gpl_lib(i, &pp->k, &c))) return VK_NULL_HANDLE;
    VkPipelineLibraryCreateInfoKHR li = {.sType = VK_STRUCTURE_TYPE_PIPELINE_LIBRARY_CREATE_INFO_KHR, .libraryCount = 4, .pLibraries = lib};
    VkGraphicsPipelineCreateInfo pi = {.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, .pNext = &li, .layout = c.pi.layout,
                                       .flags = optimized ? VK_PIPELINE_CREATE_LINK_TIME_OPTIMIZATION_BIT_EXT : 0};
    VkPipeline p = VK_NULL_HANDLE;
    if (vkCreateGraphicsPipelines(g_vk.dev, optimized ? g_vk.pcache : VK_NULL_HANDLE, 1, &pi, NULL, &p) != VK_SUCCESS) return VK_NULL_HANDLE;
    return p;
}
// (a preparation worker) the optimized build of a pipeline that was fast-linked, then it replaces the linked one
static void gpl_optimize(void *arg) {
    Pipe *pp = arg;
    VkPipeline full = gpl_link(pp, true);
    if (full) {
        __atomic_store_n(&pp->pipe, full, __ATOMIC_RELEASE);  // (the linked one stays alive: recorded commands may use it)
        stat_gpl_swaps++;
    }
}
static bool gpl_fast(Pipe *pp) {
    uint64_t t0 = SDL_GetTicksNS();
    VkPipeline fast = gpl_link(pp, false);
    if (!fast) return false;
    pp->pipe = fast;
    atomic_fetch_add(&stat_compiles, 1);
    atomic_store(&pp->state, 1);
    uint64_t nf = ++stat_gpl_fast;
    if (nf <= 3 || nf % 50 == 0)
        LOG("[gpl] pipeline new in play linked in %.2f ms (%llu so far; %llu shader libraries, %llu optimized swaps)\n",
            (SDL_GetTicksNS() - t0) / 1e6, (unsigned long long)nf, (unsigned long long)stat_gpl_libs, (unsigned long long)stat_gpl_swaps);
    run_prep_job(gpl_optimize, pp);
    return true;
}
#else
static void gpl_warm(const PipeKey *k) { (void)k; }
static bool gpl_fast(Pipe *pp) { (void)pp; return false; }
static VkPipeline gpl_link(Pipe *pp, bool optimized) { (void)pp; (void)optimized; return VK_NULL_HANDLE; }
#endif
// (a draw's pipeline not prepared: met in play) linked from libraries when it can, else the full build
static void build_pipeline_play(void *arg) {
    if (g_vk.gpl && gpl_fast(arg)) return;
    build_pipeline(arg);
}

// Dynamic vertex input (g_vk.vids): the draw's layout, as build_pipeline would bake it in
static void set_vertex_input(VkCommandBuffer cb, const VtxLayout *l) {
    VkVertexInputAttributeDescription2EXT va[32];
    VkVertexInputBindingDescription2EXT vb[17];
    uint32_t na = 0, nb = 0;
    for (int i = 0; i < 32; i++)
        if (l->attr_mask & (1u << i))
            va[na++] = (VkVertexInputAttributeDescription2EXT){.sType = VK_STRUCTURE_TYPE_VERTEX_INPUT_ATTRIBUTE_DESCRIPTION_2_EXT,
                .location = (uint32_t)i, .binding = l->attr_bind[i], .format = l->attr_fmt[i], .offset = l->attr_off[i]};
    for (uint32_t s = 0; s < 17; s++) {
        if (!(l->used_streams & (1u << s))) continue;
        bool inst = l->divisor[s] != 0;
        vb[nb++] = (VkVertexInputBindingDescription2EXT){.sType = VK_STRUCTURE_TYPE_VERTEX_INPUT_BINDING_DESCRIPTION_2_EXT,
            .binding = s, .stride = l->stride[s], .inputRate = inst ? VK_VERTEX_INPUT_RATE_INSTANCE : VK_VERTEX_INPUT_RATE_VERTEX,
            .divisor = inst ? l->divisor[s] : 1};
    }
    rec_CmdSetVertexInputEXT(cb, nb, vb, na, va);
}

// ================================================================== feedback snapshots (renderer.m resolve_feedback)
static NvnTexture *feedback_tex[4];
static VkImageView feedback_view[4];
static int nfeedback;
static uint64_t g_cur_fs_hash;
static NvnTexture *snap_tex[8];
static bool snap_ok[8];
static const char *snap_why[8];
static const char *snap_reason = "?";
static void snapshots_invalidate(NvnTexture *t) {
    for (int i = 0; i < 8; i++) if ((!t || snap_tex[i] == t) && snap_ok[i]) { snap_ok[i] = false; snap_why[i] = snap_reason; }
}

typedef struct { NvnTexture *key; TexBackend copy; } Snap;
static Snap snaps[16];
static int nsnaps;

static NvnTexture *shader_texture_object(int stage, ShaderTexture *st_) {
    int slot = ((int)st_->handle_offset - 0x20) / 8;
    uint64_t h = (slot >= 0 && slot < 32) ? st.tex[stage][slot] : (slot >= 32 && slot < 40) ? st.img[stage][slot - 32] : 0;
    uint32_t tic = h & 0xFFFFF;
    if (!h || !st.tpool || tic >= (uint32_t)st.tpool->count) return NULL;
    return ((NvnTexEntry *)st.tpool->entries)[tic].tex;
}

static bool is_attachment(NvnTexture *t) {
    if (!t) return false;
    if (t == st.rt.depth) return true;
    for (int i = 0; i < st.rt.ncolor; i++) if (t == st.rt.color[i]) return true;
    return false;
}

static TexBackend *snapshot_image(NvnTexture *t, TexBackend *src) {
    Snap *s = NULL;
    for (int i = 0; i < nsnaps; i++) if (snaps[i].key == t) s = &snaps[i];
    if (!s) {
        if (nsnaps == 16) { static int rr; s = &snaps[rr++ & 15]; } else s = &snaps[nsnaps++];
        s->key = t;
    }
    TexBackend *d = &s->copy;
    if (d->image && (d->width != src->width || d->height != src->height || d->format != src->format)) {
        vk_views_forget(d);  // (resolution change)
        vk_defer_image(d->image, d->mem);
        d->image = VK_NULL_HANDLE;
        d->mem = VK_NULL_HANDLE;
    }
    if (!d->image) {
        VkImageCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D, .format = src->format,
                                .extent = {src->width, src->height, 1}, .mipLevels = 1, .arrayLayers = 1,
                                .samples = (VkSampleCountFlagBits)src->samples, .tiling = VK_IMAGE_TILING_OPTIMAL,
                                .usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT};
        VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE};
        VK_CHECK(vmaCreateImage(g_vk.vma, &ci, &ai, &d->image, &d->mem, NULL));
        d->format = src->format; d->width = src->width; d->height = src->height; d->depth = 1; d->layers = 1; d->levels = 1;
        d->samples = src->samples; d->aspect = src->aspect; d->base_type = VK_IMAGE_VIEW_TYPE_2D;
        vk_image_init_layout(vk_cmd(), d->image, d->aspect);
    }
    return d;
}

// (debug frames) a depth image's depth values as a greyscale PGM, stretched over its own min..max
static void debug_save_depth(TexBackend *b, const char *path) {
    if (!b || !b->image || !(b->aspect & VK_IMAGE_ASPECT_DEPTH_BIT) || b->format != VK_FORMAT_D32_SFLOAT_S8_UINT) return;
    uint64_t n = (uint64_t)b->width * b->height;
    VkSpan out = vk_readback(n * 4);
    VkCommandBuffer cb = vk_cmd();
    vk_full_barrier(cb);
    VkBufferImageCopy c = {.bufferOffset = out.off, .imageSubresource = {VK_IMAGE_ASPECT_DEPTH_BIT, 0, 0, 1},
                           .imageExtent = {b->width, b->height, 1}};
    rec_CmdCopyImageToBuffer(cb, b->image, VK_IMAGE_LAYOUT_GENERAL, out.buf, 1, &c);
    renderer_flush();
    const float *d = out.ptr;
    float lo = 1e30f, hi = -1e30f;
    for (uint64_t i = 0; i < n; i++) { if (d[i] < lo) lo = d[i]; if (d[i] > hi) hi = d[i]; }
    FILE *f = fopen(path, "wb");
    if (!f) return;
    fprintf(f, "P5 %u %u 255\n", b->width, b->height);
    for (uint64_t i = 0; i < n; i++) fputc(hi > lo ? (int)((d[i] - lo) / (hi - lo) * 255.0f) : 0, f);
    fclose(f);
    LOG("[vk] saved %s (%ux%u depth %.6f..%.6f)\n", path, b->width, b->height, lo, hi);
}

// (debug) LARECOMP_COPY_TRACE=<frame>: draws' attachments / sampled textures, copies and snapshots of that frame ("[ct]")
static bool ct_on(void) {
    static const char *e = (const char *)1;
    if (e == (const char *)1) e = getenv("LARECOMP_COPY_TRACE");
    if (!e) return false;
    static uint64_t memo_f = ~0ull;
    static bool memo;
    uint64_t f = renderer_present_count();
    if (f == memo_f) return memo;
    memo_f = f;
    memo = false;
    for (const char *p = e; *p;) {
        if ((uint64_t)strtoll(p, (char **)&p, 10) == f) { memo = true; break; }
        if (*p == ',') p++; else break;
    }
    if (memo) LOG("[ct] ===== frame %llu\n", (unsigned long long)f);
    return memo;
}
static void ct_draw(Prog *pr, const char *what) {
    LOG("[ct] %s fs %016llx rt", what, (unsigned long long)g_cur_fs_hash);
    for (int i = 0; i < st.rt.ncolor; i++) if (st.rt.color[i]) LOG(" c%d=%p/%#x", i, (void *)st.rt.color[i], st.rt.color[i]->format);
    if (st.rt.depth) LOG(" d=%p/%#x%s", (void *)st.rt.depth, st.rt.depth->format, st.ds[0] && st.ds[1] ? "W" : "");
    LOG(" cm %08x vp %.0f %.0f %.0f %.0f sc %d %d %d %d | tex", st.channel_mask, st.viewport[0][0], st.viewport[0][1], st.viewport[0][2],
        st.viewport[0][3], st.scissor[0][0], st.scissor[0][1], st.scissor[0][2], st.scissor[0][3]);
    ShaderInfo *infos[2] = {pr->vi, pr->fi};
    for (int sg = 0; sg < 2; sg++)
        for (int i = 0; i < (infos[sg] ? infos[sg]->ntex : 0); i++) {
            NvnTexture *t = shader_texture_object(sg, &infos[sg]->tex[i]);
            if (t) LOG(" %s%p/%#x", sg ? "" : "v:", (void *)t, t->format);
        }
    LOG("\n");
}

// ================================================================== copy elision (depth copies)
// The game copies its main depth buffer whole, every frame, into textures that are then only sampled while the
// source keeps its depth (the water / transparency depth input), or that get their depth cleared right away
// (stencil kept). At 3x internal resolution each such copy is ~0.15 ms of pure bandwidth. Instead of copying, the
// destination becomes an alias: sampling it (and copying from it) reads the source's image. The alias ends before
// anything changes either side:
//   - the source is about to be overwritten whole (both aspects cleared): the two images swap - the destination
//     keeps the contents without a copy, the source is cleared in the destination's old image;
//   - the destination is about to be overwritten in some aspects (its depth cleared): only the other aspects are
//     copied (stencil, a quarter of the bytes);
//   - anything else (a draw writing depth / stencil, a partial clear, a copy or upload into either, the
//     destination bound as an attachment, a texture freed or reallocated): the real copy is made first.
// Only same-size, same-format, single-level, single-sample depth/stencil images, whole-image copies.
// LARECOMP_VK_COPY_OPT=0: always copy (the old behaviour).
typedef struct { NvnTexture *src, *dst; VkImage simg, dimg; } CopyAlias;
extern uint32_t vk_view_gen;
static CopyAlias aliases[8];
static int naliases;
static uint64_t stat_alias_made, stat_alias_renamed, stat_alias_partial, stat_alias_copied;

static int copy_opt(void) {
    static int on = -1;
    if (on < 0) { const char *e = getenv("LARECOMP_VK_COPY_OPT"); on = e && *e ? atoi(e) : 1; }
    return on;
}

// still valid: both textures keep the images the alias was made with (a resolution change reallocates them)
static bool alias_valid(const CopyAlias *a) {
    const TexBackend *s = a->src->backend, *d = a->dst->backend;
    return s && d && s->image == a->simg && d->image == a->dimg;
}

static void alias_drop(int i) {
    aliases[i] = aliases[--naliases];
    vk_view_gen++;  // (exec.c's per-frame view memo: the destination's views change)
}

// the real copy of the aspects asked for, into the destination's own image
static void alias_copy(CopyAlias *a, VkImageAspectFlags aspects, const char *why) {
    TexBackend *s = a->src->backend, *d = a->dst->backend;
    aspects &= d->aspect;
    if (!aspects) return;
    vk_end_pass();
    st.rt_dirty = true;
    VkCommandBuffer cb = vk_cmd();
    vk_full_barrier(cb);
    gp_mark(cb, "copy texture (deferred, %s%s) %ux%u", why, aspects == d->aspect ? "" : ", stencil only", a->dst->width, a->dst->height);
    VkImageCopy c = {.srcSubresource = {aspects, 0, 0, 1}, .dstSubresource = {aspects, 0, 0, 1}, .extent = {d->width, d->height, 1}};
    rec_CmdCopyImage(cb, s->image, VK_IMAGE_LAYOUT_GENERAL, d->image, VK_IMAGE_LAYOUT_GENERAL, 1, &c);
    if (aspects == d->aspect) stat_alias_copied++; else stat_alias_partial++;
    if (ct_on()) LOG("[ct] alias copy %p -> %p aspects %#x (%s)\n", (void *)a->src, (void *)a->dst, aspects, why);
}

// t is about to be written; full: the aspects of it the write overwrites whole (0: unknown / partial)
static void alias_before_write(NvnTexture *t, VkImageAspectFlags full, const char *why) {
    if (!naliases || !t) return;
    for (int i = naliases - 1; i >= 0; i--) {
        CopyAlias *a = &aliases[i];
        if (!alias_valid(a)) { alias_drop(i); continue; }
        if (a->dst != t) continue;
        // (LARECOMP_VK_COPY_OPT=2: all aspects even then - for comparing the stencil-only copy's cost)
        alias_copy(a, ((TexBackend *)t->backend)->aspect & (copy_opt() == 2 ? ~0u : ~full), why);
        alias_drop(i);
    }
    NvnTexture *heir = NULL;  // t overwritten whole: one destination can take its image instead of a copy
    if (t->backend && (((TexBackend *)t->backend)->aspect & ~full) == 0)
        for (int i = 0; i < naliases && !heir; i++) if (aliases[i].src == t) heir = aliases[i].dst;
    for (int i = naliases - 1; i >= 0; i--) {
        CopyAlias *a = &aliases[i];
        if (a->src != t || a->dst == heir) continue;
        alias_copy(a, ((TexBackend *)a->dst->backend)->aspect, why);
        alias_drop(i);
    }
    int rename = -1;
    for (int i = 0; i < naliases; i++) if (heir && aliases[i].src == t && aliases[i].dst == heir) rename = i;
    if (rename >= 0) {
        CopyAlias *a = &aliases[rename];
        TexBackend *s = a->src->backend, *d = a->dst->backend;
        vk_end_pass();
        st.rt_dirty = true;
        VkImage im = s->image; s->image = d->image; d->image = im;
        VmaAllocation m = s->mem; s->mem = d->mem; d->mem = m;
        vk_views_forget(s);
        vk_views_forget(d);
        stat_alias_renamed++;
        if (ct_on()) LOG("[ct] alias rename %p -> %p (%s)\n", (void *)a->src, (void *)a->dst, why);
        alias_drop(rename);
    }
}

// the texture whose image holds t's contents (t itself unless it is an alias)
static NvnTexture *alias_read(NvnTexture *t) {
    for (int i = 0; i < naliases; i++)
        if (aliases[i].dst == t) {
            if (alias_valid(&aliases[i])) return aliases[i].src;
            alias_drop(i);
            return t;
        }
    return t;
}

// copy_texture: a whole-image copy that can be an alias instead (true: done)
static bool alias_make(NvnTexture *src, NvnTexture *dst, TexBackend *s, TexBackend *d) {
    if (!copy_opt() || src == dst) return false;
    if (!(s->aspect & (VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT))) return false;
    if (s->format != d->format || s->width != d->width || s->height != d->height || s->aspect != d->aspect || s->levels != 1 ||
        d->levels != 1 || s->layers != 1 || d->layers != 1 || s->depth != 1 || d->depth != 1 || s->samples != 1 || d->samples != 1 ||
        s->base_type != d->base_type || s->presented || d->presented || !s->image || !d->image || !s->gpu_owned || !d->gpu_owned)
        return false;
    // the destination's previous contents (or alias) are replaced whole; a destination that is itself the source of
    // aliases gets those resolved first
    alias_before_write(dst, d->aspect, "copy dst");
    src = alias_read(src);  // (a copy of an alias: of its source)
    s = src->backend;
    if (src == dst) return true;  // (copied back onto itself)
    if (naliases == (int)(sizeof aliases / sizeof aliases[0])) return false;
    aliases[naliases++] = (CopyAlias){src, dst, s->image, d->image};
    vk_view_gen++;
    stat_alias_made++;
    return true;
}

// textures.c: t is being freed - an alias source hands its contents over first
void vk_alias_texture_destroyed(NvnTexture *t) {
    if (naliases) alias_before_write(t, 0, "freed");
}
void vk_alias_reset(void) { naliases = 0; }  // (reboot: every texture goes)

// (renderer_stats, once per stats interval) copies made aliases / renamed / partly or fully copied later
void vk_alias_stats(void) {
    static int n;
    if (!stat_alias_made || (n++ > 5 && n % 30)) return;
    LOG("[vk] copy alias: %llu made, %llu renamed, %llu stencil-only, %llu copied later (live %d)\n",
        (unsigned long long)stat_alias_made, (unsigned long long)stat_alias_renamed, (unsigned long long)stat_alias_partial,
        (unsigned long long)stat_alias_copied, naliases);
    stat_alias_made = stat_alias_renamed = stat_alias_partial = stat_alias_copied = 0;
}

// draws: attachments written (or a destination bound at all) end the aliases involved
static void alias_draw_check(void) {
    if (!naliases) return;
    for (int i = 0; i < st.rt.ncolor; i++)
        if (st.rt.color[i]) alias_before_write(st.rt.color[i], 0, "color target");
    NvnTexture *d = st.rt.depth;
    if (!d) return;
    bool writes = (st.ds[0] && st.ds[1]) || (st.ds[3] && ((st.stencil_mask[0] | st.stencil_mask[1]) & 0xFF));
    bool is_dst = false;
    for (int i = 0; i < naliases; i++) is_dst |= aliases[i].dst == d;
    if (writes || is_dst) alias_before_write(d, 0, writes ? "depth write" : "dst bound");
}

static void resolve_feedback(Prog *pr) {
    nfeedback = 0;
    static int off = -1;
    if (off < 0) off = getenv("LARECOMP_NO_FEEDBACK") != NULL;
    if (off) return;
    ShaderInfo *infos[2] = {pr->vi, pr->fi};
    for (int sg = 0; sg < 2; sg++)
        for (int i = 0; i < infos[sg]->ntex; i++) {
            NvnTexture *t = shader_texture_object(sg, &infos[sg]->tex[i]);
            if (!is_attachment(t)) continue;
            bool have = false;
            for (int k = 0; k < nfeedback; k++) have |= feedback_tex[k] == t;
            if (have || nfeedback == 4) continue;
            static int nosnap = -1;
            if (nosnap < 0) nosnap = getenv("LARECOMP_NO_SNAPSHOT_REUSE") != NULL;
            int si = -1;
            for (int k = 0; k < 8; k++) if (snap_tex[k] == t) si = k;
            bool self_write = t == st.rt.depth && st.ds[0] && st.ds[1];
            TexBackend *src = vk_tex(t, true);
            // SwitchRecomp: the depth attachment sampled by a draw that writes neither depth nor stencil (soft particles,
            // distortion: attack effects) is a read-only feedback loop, which Vulkan allows in the GENERAL layout every
            // image here uses, so it is sampled in place. Each copy was the whole depth buffer - 4K: 0.25 ms, 16 a frame
            // in big attacks (4 ms). LARECOMP_VK_DEPTH_SNAP=1: copy as before.
            static int dsnap = -1;
            if (dsnap < 0) dsnap = getenv("LARECOMP_VK_DEPTH_SNAP") != NULL;
            bool ds_writes = (st.ds[0] && st.ds[1]) || (st.ds[3] && ((st.stencil_mask[0] | st.stencil_mask[1]) & 0xFF));
            if (!dsnap && t == st.rt.depth && !ds_writes && src && src->image && src->samples == 1 &&
                (src->aspect & VK_IMAGE_ASPECT_DEPTH_BIT)) {
                static const VkComponentMapping idm = {0};
                if (depth_read_safe != t) {  // depth written since the last barrier: end the pass, order the writes first
                    vk_end_pass();
                    vk_full_barrier(vk_cmd());
                    st.rt_dirty = true;
                    depth_read_safe = t;
                    stat_depth_inplace_breaks++;
                }
                feedback_tex[nfeedback] = t;
                feedback_view[nfeedback++] = vk_image_view(src, VK_IMAGE_VIEW_TYPE_2D, src->format, 0, 1, 0, 1, idm, VK_IMAGE_ASPECT_DEPTH_BIT);
                stat_depth_inplace++;
                continue;
            }
            Snap *existing = NULL;
            for (int k = 0; k < nsnaps; k++) if (snaps[k].key == t && snaps[k].copy.image) existing = &snaps[k];
            VkImageAspectFlags sa = src->aspect & VK_IMAGE_ASPECT_DEPTH_BIT ? VK_IMAGE_ASPECT_DEPTH_BIT : src->aspect;
            static const VkComponentMapping id = {0};
            if (!nosnap && si >= 0 && (snap_ok[si] || self_write) && existing) {
                feedback_tex[nfeedback] = t;
                feedback_view[nfeedback++] = vk_image_view(&existing->copy, VK_IMAGE_VIEW_TYPE_2D, src->format, 0, 1, 0, 1, id, sa);
                continue;
            }
            stat_feedback_copies++;
            if (ct_on()) LOG("[ct] snapshot %p %ux%u (was %s, si %d)\n", (void *)t, src->width, src->height, si >= 0 ? snap_why[si] : "new", si);
            vk_end_pass();
            TexBackend *dst = snapshot_image(t, src);
            VkCommandBuffer cb = vk_cmd();
            vk_full_barrier(cb);
            gp_mark(cb, "feedback snapshot %ux%u fmt %d", src->width, src->height, src->format);
            VkImageCopy rg = {.srcSubresource = {src->aspect, 0, 0, 1}, .dstSubresource = {src->aspect, 0, 0, 1},
                              .extent = {src->width, src->height, 1}};
            rec_CmdCopyImage(cb, src->image, VK_IMAGE_LAYOUT_GENERAL, dst->image, VK_IMAGE_LAYOUT_GENERAL, 1, &rg);
            if (g_debug_frame && (src->aspect & VK_IMAGE_ASPECT_DEPTH_BIT)) {
                static int nd;
                char path[128];
                snprintf(path, sizeof path, "build/fbdepth_%03d_src.pgm", nd);
                debug_save_depth(src, path);
                snprintf(path, sizeof path, "build/fbdepth_%03d_snap.pgm", nd++);
                debug_save_depth(dst, path);
                cb = vk_cmd();
            }
            feedback_tex[nfeedback] = t;
            feedback_view[nfeedback++] = vk_image_view(dst, VK_IMAGE_VIEW_TYPE_2D, src->format, 0, 1, 0, 1, id, sa);
            if (si < 0) { static int rr; si = rr++ & 7; snap_tex[si] = t; }
            snap_ok[si] = true;
            st.rt_dirty = true;
        }
}

// ================================================================== resource binding
static VkDescriptorBufferInfo ubo_span(VkSpan s, uint64_t size) {
    uint64_t max = g_vk.props.limits.maxUniformBufferRange;
    return (VkDescriptorBufferInfo){s.buf, s.off, size > max ? max : size};
}

// Lean constant blocks: the scale table (66 rows, 1 KB) and the driver constants (up to 2 KB) were zero-filled in
// full and compared in full per stage and draw, although only a few rows / entries carry anything. These build and
// compare only those (the scale table's rows 0..ntex and 65; the driver constants' storage buffer entries below the
// size the shader reads) and write the same bytes as before. LARECOMP_VK_NO_CBUF_LEAN=1: the full blocks, as before.
static int cbuf_lean_v = -1;
static bool cbuf_lean(void) {
    if (cbuf_lean_v < 0) cbuf_lean_v = getenv("LARECOMP_VK_NO_CBUF_LEAN") == NULL;
    return cbuf_lean_v;
}
// The scale table of a graphics stage: rows 0..nt and 65 of rs are set, the rows between are zero (not read from rs).
static VkSpan rscale_dedupe(int sg, const float rs[66][4], int nt) {
    static struct { uint64_t seq; int nt; float r[66][4]; VkSpan span; } last[2];
    uint64_t seq = vk_pending_seq();
    size_t used = (size_t)(nt + 1) * 16;
    if (last[sg].seq == seq && last[sg].nt == nt && !memcmp(last[sg].r, rs, used) && !memcmp(last[sg].r[65], rs[65], 16)) {
        prof_cb_reused++;
        return last[sg].span;
    }
    VkSpan s = vk_transient(66 * 16, 256);
    memcpy(s.ptr, rs, used);
    if (nt < 64) memset((uint8_t *)s.ptr + used, 0, (size_t)(64 - nt) * 16);
    memcpy((uint8_t *)s.ptr + 65 * 16, rs[65], 16);
    last[sg].seq = seq; last[sg].nt = nt; memcpy(last[sg].r, rs, used); memcpy(last[sg].r[65], rs[65], 16); last[sg].span = s;
    prof_cb_copied++;
    return s;
}
// ---- storage buffers the game rewrites one frame ahead (overlap; renderer.m snap_storage)
// The game's tiled light / exposure lists: each frame its CPU memcpys the list for the frame after this one into the
// buffer the frame being drawn reads (7281e33500+32640 and 7281e3bd00+2040, alternating by frame), which the Switch's
// fence made safe. With the fence deferred that copy lands while the GPU still reads the list: screen-aligned tiles
// without shadow, a dark saturated picture when the exposure program (72a8da6000) reads it - worse the slower the GPU.
// Other storage data (the skinning program 72a8da0000's outputs, read in place by the exposure program and by draws
// binding them as vertex data from an offset into the pool: BowWow's body) is only ever written by the GPU and must
// stay where the game put it.
// Which is which is decided per memory range, with no wait and no probe of the programs (renderer.m 660bead). A range
// a draw reads as storage is shader-consumed game data (the lists): COPY for good - every binder of it, the compute
// dispatches that read or modify it too, works on a copy taken at translation, refreshed whenever its data changes
// (hash) and otherwise kept, so the GPU's own modifications stay. The CPU's rewrite can't be told from the data:
// standing still it rewrites the same bytes, and the boxes come from the GPU reading the list while it is rewritten
// (an M6 at 4x in the woods), so no hash decides this case - and on the title screen a probe would have settled the
// lists in place for good. A range only compute slots bind gets a one-frame PROBE on its first use in a level (all
// binders on the copy, the GPU can't touch the original) and its next use looks at the original: changed, the CPU
// rewrites it - COPY; unchanged, a GPU output or static (the skinning outputs, which draws then bind as vertex data
// from an offset into the pool) - IN PLACE for good, probed again when the level changes or after 10 s unused. With
// the write watch below (the default where the heap import allows it) a compute-only range starts in place and is
// copied from the first CPU store into it instead - the probe is the fallback; a copied range is never demoted. Each
// range's decision is logged once ("[snap] ...", the small per-object ranges capped). ~100 KB copied and hashed per
// frame in the field.
// Where the copies live: shaders address storage by guest address through the heap import (one buffer, lazy chunks,
// gfast's copy of the bound ranges), which covers only the heap the game set up (gmem_heap_size; Metal has the whole
// range in one buffer and uses its top). So the ring sits right after the game's heap and gmem_heap_size includes it:
// the one-buffer import takes it in, lazy mode imports its chunk when a copy is first bound (gmem_chunk_bind touches
// the effective addresses), gfast copies from it. Windows commits it (a userptr import needs committed pages).
// The ring is two halves: copies fill one; when it is full the submission pending then is noted for it and the other
// half is taken, after waiting for the submission noted when that half was left - so its freed slots are idle. Live
// copies stay where they are across switches (the allocator walks past them; rs_copy_make), so the GPU's own writes
// into a copy survive; a copy unused for 10 s is released. At ~100 KB a frame that wait is long satisfied; a half
// filling within one submission (not a real case) binds the original for that draw.
// LARECOMP_OVERLAP_SNAP=0: off (everything in place, as before: shows the race).
#define SNAP_HALF (8ull << 20)
#define SNAP_RING (2 * SNAP_HALF)
enum { RS_PROBE, RS_COPY, RS_PLACE };
typedef struct { uint64_t addr, size, copy, pristine, hash, frame, seg_hash[3]; uint32_t gen, level, wgen, looks; uint8_t mode, gpu_parts, wclass, rewrites; bool cs_bound, draw_bound; } RangeState;  // (wgen, seg_hash, looks, gpu_parts, wclass: watch_check; pristine: rs_copy_make; rewrites: watch_cpu_in_allocation)
#define RS_TAB_MAX 4096
static RangeState rs_tab[RS_TAB_MAX];
static uint64_t rs_store_frame[RS_TAB_MAX];  // (watch: the frame of the previous CPU write seen on a range's own pages)
static int nrs;
// SwitchRecomp: the table's size (entries in use before the oldest is evicted). In fights MUA3 cycles through more
// compute ranges than 512: every log with "evicted (table full)" lines also had bursts of ~85 ms frames (11 FPS),
// every log without them had none. SWR_LAS_SNAP_TAB=<n> (16..4096) sets it - small to bring the bursts on for a
// measurement. Default 512, as before.
static int rs_cap(void) {
    static int v = -1;
    if (v < 0) { const char *e = getenv("SWR_LAS_SNAP_TAB"); v = e ? atoi(e) : 512; if (v < 16) v = 16; if (v > RS_TAB_MAX) v = RS_TAB_MAX; }
    return v;
}
static int snap_state = -1;        // -1 not decided (the heap not set up yet), 0 off, 1 on
static uint64_t snap_base;         // heap offset of the ring (on)
static uint64_t snap_off;          // used bytes of the current half
static int snap_half;              // the half being filled
static uint64_t snap_half_seq[2];  // the submission pending when each half was last left (its copies may be in use until then)
static uint32_t snap_gen = 1;      // (bumped at a half switch: older copies are never bound again)
static uint32_t rs_level_gen = 1;
static Range sb_eff[6][16];        // the current draw's / dispatch's storage table with the copies' addresses (snap_apply)
static bool sb_eff_on;
static inline const Range *sbufs(int stage) { return sb_eff_on ? sb_eff[stage] : st.sbuf[stage]; }

static uint64_t range_hash(uint64_t addr, uint64_t size) {
    const uint64_t *w = (const uint64_t *)swr_las_pointer(addr);
    uint64_t h = 1469598103934665603ull, n = size / 8;
    for (uint64_t i = 0; i < n; i++) h = (h ^ w[i]) * 1099511628211ull;
    return h;
}
static void snap_ring_import_tail(void);  // (with the lazy chunks below)
// Decided once the game's heap is set up (SetHeapSize), which is before anything is drawn: the ring follows the heap.
static bool snap_on(void) {
    if (snap_state >= 0) return snap_state;
    uint64_t heap = kernel_heap_size();
    if (!heap) return false;  // (not decided yet)
    const char *e = getenv("LARECOMP_OVERLAP_SNAP");
    snap_state = (!e || atoi(e) != 0) && overlap_on();
    if (snap_state) {
        snap_base = (heap + 0xFFFF) & ~0xFFFFull;  // (minImportedHostPointerAlignment: 64 KB at most)
        if (snap_base + SNAP_RING > HEAP_MAX) {
            snap_state = 0;
            LOG("[vk] storage snapshots off: the game's heap fills the range\n");
        } else {
            plat_commit(HEAP_BASE + snap_base, SNAP_RING);  // (Windows: backed before the import pins it)
            LOG("[vk] storage buffers the CPU rewrites: copies at %llx (%llu MB ring after the game's heap)\n",
                (unsigned long long)(HEAP_BASE + snap_base), (unsigned long long)(SNAP_RING >> 20));
            snap_ring_import_tail();  // (lazy chunks: one imported short of the ring already is imported again over it)
        }
    }
    return snap_state;
}
static uint64_t snap_ring_end(void) { return snap_on() ? snap_base + SNAP_RING : 0; }  // (heap offset; 0: no ring)
static void snap_reset(void) {  // (vk_exec_reset: a reboot - the heap is set up again, its pages replaced)
    snap_state = -1;
    snap_base = snap_off = 0;
    snap_half = 0;
    snap_half_seq[0] = snap_half_seq[1] = 0;
    snap_gen++;
    nrs = 0;
    sb_eff_on = false;
}
static void rs_level_tick(void) {  // (a new level: every range is probed again on its next use)
    extern const char *game_level_name(void);
    static char last[64];
    const char *lv = game_level_name();
    if (lv && strncmp(lv, last, sizeof last - 1)) { snprintf(last, sizeof last, "%s", lv); rs_level_gen++; }
}
static void rs_log(RangeState *e, const char *what, bool cs_slot, uint64_t f) {  // (rare: a new range, a decision)
    static int n;
    if (e->size >= 2040 ? n < 100000 : n++ < 200)  // (the small per-object ranges are many: capped)
        LOG("[snap] %llx+%llu %s (%s bind, frame %llu)\n", (unsigned long long)e->addr, (unsigned long long)e->size, what, cs_slot ? "compute" : "draw", (unsigned long long)f);
}
// A copy lives until its entry remakes it (the original changed) or releases it (unused for 10 s): a half switch no
// longer remakes every copy from its original, which lost the GPU's own writes into a copy - the exposure program's
// into the lists - for a frame (renderer.m 1ea4b16). The allocator moves forward through the current half and walks
// past live copies; a slot freed by a remake (the GPU may still read it) is reused only after the half is left and
// taken again, which waits for the submission pending when it was left - the same guarantee as before.
// The offset in the current half where `need` bytes fit from `at` on, skipping live copies (with their pristine
// images); ~0 when none
static uint64_t rs_ring_fit(uint64_t at, uint64_t need) {
    uint64_t half_lo = HEAP_BASE + snap_base + (uint64_t)snap_half * SNAP_HALF;
    for (bool moved = true; moved && at + need <= SNAP_HALF;) {
        moved = false;
        for (int i = 0; i < nrs; i++) {
            const RangeState *o = &rs_tab[i];
            if (!o->copy || o->copy < half_lo || o->copy >= half_lo + SNAP_HALF) continue;
            uint64_t olo = o->copy - half_lo, ohi = (olo + o->size * (o->pristine ? 2 : 1) + 255) & ~255ull;
            if (at < ohi && at + need > olo) { at = ohi; moved = true; }
        }
    }
    return at + need <= SNAP_HALF ? at : ~0ull;
}
// `need` bytes (256-aligned) of the ring past the live copies: their guest address, or 0 when none can be taken now
// (see the half switch above). A copy being remade is skipped too: the merge in rs_copy_make reads it.
static uint64_t ring_take(uint64_t need) {
    uint64_t at = rs_ring_fit((snap_off + 255) & ~255ull, need);
    if (at == ~0ull) {  // this half is full: the other one, once the GPU is done with what it held
        int other = snap_half ^ 1;
        uint64_t seq = snap_half_seq[other], done = vk_completed_seq();
        if (seq > done) {
            if (seq > renderer_issued_seq()) return 0;  // (still being recorded: can't be waited for - in place this once)
            wait_why = "storage snapshot ring";
            vk_wait_seq(seq);
        }
        snap_half_seq[snap_half] = vk_pending_seq();
        snap_half = other;
        snap_off = 0;
        at = rs_ring_fit(0, need);
        if (at == ~0ull) {  // (the half is all live copies: not in practice - 512 entries, most far smaller)
            static int warned;
            if (warned++ < 3) LOG("[snap] copy ring full: %llu bytes in place\n", (unsigned long long)need);
            return 0;
        }
    }
    snap_off = at + need;
    return HEAP_BASE + snap_base + (uint64_t)snap_half * SNAP_HALF + at;
}
// A copy a compute dispatch binds carries the GPU's own writes into it (the exposure program 72a8da6000 keeps its
// adaptation state in the 2040-byte exposure list it reads and writes; the lists' tile data beside it is the CPU's).
// When the CPU changes the original the copy is remade from it - and the GPU's state went back to whatever the
// original held when the copy was first taken: the screen at half brightness for one frame (the path by the Face
// Shrine; two frames three apart, one per list buffer; renderer.m 69a3524). So such a copy keeps a pristine image of
// what it was copied from right behind it, and a remake merges: a byte the GPU changed (copy != pristine) that the
// CPU didn't (original == pristine) keeps the GPU's value; everything else is the original's, the CPU's write winning
// where both changed (its write is the later one, as in place). Draw-only copies have no GPU state and no image.
// A copy of e's range in the ring: its guest address, or 0 when none can be made now
static uint64_t rs_copy_make(RangeState *e, uint64_t h) {
    bool keep = e->cs_bound;
    uint64_t old = e->copy, old_p = e->pristine;
    uint64_t at = ring_take((e->size * (keep ? 2 : 1) + 255) & ~255ull);
    if (!at) return 0;
    uint8_t *dst = (uint8_t *)swr_las_pointer(at);
    const uint8_t *src = (const uint8_t *)swr_las_pointer(e->addr);
    memcpy(dst, src, e->size);
    if (keep && old && old_p) {
        const uint8_t *oc = (const uint8_t *)swr_las_pointer(old), *op = (const uint8_t *)swr_las_pointer(old_p);
        uint64_t kept = 0;
        for (uint64_t i = 0; i < e->size; i++) if (oc[i] != op[i] && src[i] == op[i]) { dst[i] = oc[i]; kept++; }
        if (kept) {
            static int n;
            extern uint64_t renderer_exec_frame(void);
            if (n++ < 20 || getenv("LARECOMP_LOG_BINDS"))
                LOG("[snap] %llx+%llu remade: %llu bytes of the GPU's kept (frame %llu)\n", (unsigned long long)e->addr,
                    (unsigned long long)e->size, (unsigned long long)kept, (unsigned long long)renderer_exec_frame());
        }
    }
    e->copy = at;
    if (keep) { e->pristine = at + e->size; memcpy(swr_las_pointer(e->pristine), src, e->size); }
    else e->pristine = 0;
    e->hash = h, e->gen = snap_gen;
    stat_snap_bytes += e->size;
    stat_snap_copies++;
    return e->copy;
}
static void rs_release_unused(uint64_t f) {  // (every 600 frames) copies of entries unbound for 10 s go back to the ring
    static uint64_t last;
    if (f - last < 600) return;
    last = f;
    for (int i = 0; i < nrs; i++) if (rs_tab[i].copy && f - rs_tab[i].frame > 600) rs_tab[i].copy = rs_tab[i].pristine = 0;
}
// Write watch (compute-only ranges; renderer.m cf98fff / c3580a8). The CPU's rewrite of a range can't be seen in its
// bytes (the light lists are rewritten with the same bytes while the view stands still, and the race is the GPU reading
// them mid-rewrite), so a range bound only by compute slots starts in place and the OS's page write tracking tells,
// at its first bind of each frame, whether the CPU wrote any of its pages since the last look: then it is copied from
// then on. The tracking is the vertex cache's and the texture upload checks' (plat_written_pages, the shared page
// generations vc_page_gen): Windows GetWriteWatch over the guest window reserved with MEM_WRITE_WATCH, Linux the
// userfaultfd asynchronous write-protect bits read with PAGEMAP_SCAN. Neither changes a page's protection, and
// neither sees the GPU's own writes (DMA sets no dirty bit): a GPU output stays in place. The Metal backend
// write-protects the pages and catches the store in the fault handler instead; on Windows that (VirtualProtect on
// pages imported with VK_EXT_external_memory_host, NVIDIA) left the GPU reading wrong data - the picture at half
// brightness, grass and HUD digits missing - so the Vulkan backend never changes the protection of imported memory.
// Where the OS gives no tracking (Linux over a userptr or dma-buf heap: the tracking is off there, a kernel without
// PAGEMAP_SCAN, a Windows window reserved without write watch) the one-frame hash probe is the fallback, logged.
// Page granularity (4 KB; 16 KB and 64 KB kernels on arm64 Linux as the kernel reports): a store into a neighbour on
// the same page marks the range too (the lists share a page) - copied, the safe side - except a page shared with a
// small parameter block (watch_check), and a single write (an initialisation) doesn't copy (snap_storage).
// LARECOMP_OVERLAP_WATCH=0: off (compute-only ranges get the one-frame hash probe, as before).
static bool heap_is_userptr(void);  // (with the heap import below)
static int pages_cpu_written(uint64_t addr, uint64_t size, uint32_t since, uint32_t *now);  // (the page tables below)
#define WATCH_PAGE 4096ull  // (the page tables' page, VC_PAGE below)
static bool watch_on(void) {
    static int on = -1;
    if (on < 0) {
        const char *e = getenv("LARECOMP_OVERLAP_WATCH");
        uint32_t g;
        on = !e || atoi(e) != 0;
        if (on && pages_cpu_written(HEAP_BASE, 4096, 0, &g) < 0) {
            on = 0;
            LOG("[vk] storage write watch off: no page write tracking%s (the hash probe instead)\n", heap_is_userptr() ? " over a userptr heap import" : "");
        } else LOG("[vk] storage write watch %s (compute-bound ranges copied once the OS's page write tracking sees a CPU write; no page protection)\n",
                   on ? "on" : "off (LARECOMP_OVERLAP_WATCH=0)");
    }
    return on;
}
// Did the CPU write any page of the range since the range last looked (e->wgen)? The look stamps the pages (every
// look resets the OS bits, so the generation table carries what other lookers saw). 1 written, 0 not, -1 no tracking.
// A page dirty bit can't tell which range on the page was stored to. A store into a small parameter block (the
// skinning dispatch's 12-byte slot 5, rewritten every frame) says nothing about the buffers beside it: counted as
// theirs, it copied BowWow's skinning output - a GPU output the CPU reads back every frame (his chain) - so the
// dispatch wrote the copy, the CPU read the frozen original, and his body came apart as a companion indoors (Metal
// 1ea4b16). So a range of 256 bytes or more counts only its dirty pages that no watched range under 256 bytes shares;
// the light / exposure lists (32640 / 2040 bytes, one allocation the CPU memcpys) share pages only with each other
// and keep their coverage. A small range counts every dirty page of its own.
// Nor does a store beside a GPU output on a page it shares with other memory (#355, Linux: BowWow's outputs next to
// per-frame constants and CPU-written draw buffers - wherever the heap put them - were copied and his body came
// apart in the Witch's hut and in Sale's house). Metal's fault handler sees the store's address; the page bits
// don't, so the watch learns which parts of a range the GPU writes (renderer.m c50a999 learns it per program, with a
// GPU wait; the translator can't say which storage slot a store goes to - its pointers are formed once and reused
// across loops and indirect branches, some loaded from memory): while a range is in place, a part of it whose pages
// the CPU didn't touch since the last look - asked again after the hash, so a store landing between the look and
// the hash isn't taken for the GPU's - but whose bytes changed was written by the GPU (DMA sets no dirty bit).
// Parts: the range's bytes on its first page, on its pages wholly inside it, on its last page (gpu_parts bits 0-2;
// the first 4 KB of each are hashed). A store on a page wholly its own always counts. A store on its first or last
// page (shared with other memory) doesn't when that part, or its inner part (an output is written whole: BowWow's
// 22048-byte ones, whose first page a CPU-rewritten draw buffer shares, so it is never clean), or - for a range
// without an inner part - its other edge part is GPU-written. The light / exposure lists, which a program writes
// too, are rewritten by the CPU every frame - their pages are never clean - so they never look written by the GPU.
// A store on a shared page counts from a range's third look on, so the GPU's first writes (two frames at most with
// the overlap) are seen first. Learning starts again when a range is bound after more than 8 frames without or on a
// new level (snap_storage: the heap may hold something else there now) and stops after 600 looks.
// Which storage slots each compute program stores into, as the GPU reports it (#355): the GLSL compute path looks up
// every store's address in the dispatch's table of bound ranges (gfast, translate.c gfindw) and stamps the range it
// lands in; gfast_flags reads the stamps back once the dispatch is done and notes them here, per program code address
// (a program's slots keep their roles). A slot is written once a dispatch was seen storing into it, read once 8
// dispatches covering it stored nothing there; a program without stores (no STG) writes none. Until then: unknown,
// and the page heuristic in watch_check decides. The translator alone can't tell (store pointers are formed once and
// reused across loops and indirect branches, some loaded from memory).
#define CSW_MAX 128
typedef struct { uint64_t code; uint16_t written; uint8_t seen[16]; } CsWrites;
static CsWrites csw_tab[CSW_MAX];
static int ncsw;
static CsWrites *csw_of(uint64_t code, bool add) {
    if (!code) return NULL;
    for (int i = 0; i < ncsw; i++) if (csw_tab[i].code == code) return &csw_tab[i];
    if (!add || ncsw == CSW_MAX) return NULL;
    CsWrites *w = &csw_tab[ncsw++];
    memset(w, 0, sizeof *w);
    w->code = code;
    return w;
}
// One dispatch's report: the slots its table covered and the ones it stored into
static void csw_note(uint64_t code, uint16_t covered, uint16_t written) {
    CsWrites *w = csw_of(code, true);
    if (!w) return;
    uint16_t fresh = written & ~w->written;
    w->written |= written;
    for (int i = 0; i < 16; i++) if ((covered >> i & 1) && w->seen[i] < 255) w->seen[i]++;
    if (fresh) {
        static int logged;
        if (logged++ < 64) LOG("[snap] compute %llx stores into storage slots %#x (the GPU's report)\n", (unsigned long long)code, w->written);
    }
}
// 1: the program stores into the slot, 0: it doesn't, -1: not known yet
static int cs_slot_class(uint64_t code, bool stores, int slot) {
    if (!stores) return 0;
    const CsWrites *w = csw_of(code, false);
    if (!w) return -1;
    if (w->written >> slot & 1) return 1;
    return w->seen[slot] >= 8 ? 0 : -1;
}
static int snap_slot_class = -1;  // (snap_apply: the class of the compute slot being bound; -1 unknown)
static bool st_cs_stores;         // (the dispatch being recorded: its program stores - STG - at all)
// wclass bits of a range: 1 bound in a slot its program stores into, 2 in a slot it doesn't, 4 in a slot not known yet
static uint8_t wclass_bit(int cls) { return cls == 1 ? 1 : cls == 0 ? 2 : 4; }

// A watched range under 256 bytes (a parameter block) on the page at plo, other than e (watch_check)
static bool watch_small_mate(const RangeState *e, uint64_t plo) {
    for (int k = 0; k < nrs; k++) {
        const RangeState *o = &rs_tab[k];
        if (o != e && o->size < 256 && o->cs_bound && o->addr < plo + WATCH_PAGE && plo < o->addr + o->size) return true;
    }
    return false;
}
// A range a program stores into (the GPU's report; wclass 1) is the GPU's output: a store on a page it shares with other
// memory is a neighbour's - BowWow's outputs, eyes included, beside per-frame CPU data (#355). It is the CPU's when it
// lands on a page wholly inside the range or inside its allocation - the watched ranges of 256 bytes or more around it,
// less than 256 bytes apart, compute-bound: the light / exposure lists, one allocation the CPU memcpys (its two big
// lists' pages) while the exposure program stores into the small ones, which share their pages with each other.
// Another range's pages count only once that range was copied for writes on pages wholly its own (rewrites): BowWow's
// skinning outputs (22048 / 3104 bytes, 66144 for the small BowWows) lie back to back, under 256 bytes apart, and his
// spawn makes one initialisation store into each - counted for every neighbour, two spawns' worth within 8 frames
// copied one, the dispatch wrote the copy while the CPU read the frozen original, and his body came apart after an
// area load (#463; Metal ebe19c7). The big light lists are rewritten every frame: copied for their own writes a frame
// or two before the small ones follow.
// 1: a CPU write since `since`, 0: none seen.
static const char *watch_why;  // (the evidence watch_check's last 1 rests on: the copy decision's log)
static int watch_cpu_in_allocation(const RangeState *e, uint32_t since) {
    uint64_t lo = e->addr, hi = e->addr + e->size;
    for (bool grew = true; grew;) {
        grew = false;
        for (int k = 0; k < nrs; k++) {
            const RangeState *o = &rs_tab[k];
            if (o->size < 256 || !o->cs_bound || o->addr >= hi + 256 || o->addr + o->size + 256 <= lo) continue;
            if (o->addr < lo) lo = o->addr, grew = true;
            if (o->addr + o->size > hi) hi = o->addr + o->size, grew = true;
        }
    }
    for (int k = -1; k < nrs; k++) {  // (e itself, then the allocation's other ranges: a page wholly inside one of them)
        const RangeState *o = k < 0 ? e : &rs_tab[k];
        if (k >= 0 && (o == e || !o->rewrites || o->size < 256 || !o->cs_bound || o->addr < lo || o->addr + o->size > hi)) continue;
        uint64_t p1 = (o->addr + WATCH_PAGE - 1) & ~(WATCH_PAGE - 1), pe = (o->addr + o->size) & ~(WATCH_PAGE - 1);
        uint32_t g;
        if (p1 < pe && pages_cpu_written(p1, pe - p1, since, &g) == 1) { watch_why = k < 0 ? "a page wholly its own" : "a page of a rewritten range beside it"; return 1; }
    }
    return 0;
}
static int pages_seen_written(uint64_t addr, uint64_t size, uint32_t since);  // (the page tables below: no OS query)
static int watch_check(RangeState *e) {
    uint32_t since = e->wgen, now = e->wgen;
    int w = pages_cpu_written(e->addr, e->size, since, &now);  // (stamps every page of the range: the parts below read the stamps)
    e->wgen = now;
    if (w < 0) return w;
    if (e->wclass & 1) return w == 1 ? watch_cpu_in_allocation(e, since) : 0;  // (a program stores into it: the GPU said so)
    watch_why = "a page of a small range";
    if (e->size < 256) return w;
    watch_why = "a page of an input";
    if (e->wclass == 2) {  // (only ever bound where its programs don't store: an input - every dirty page counts, e69a0df)
        if (w != 1) return 0;
        for (uint64_t plo = e->addr & ~(WATCH_PAGE - 1); plo < e->addr + e->size; plo += WATCH_PAGE)
            if (!watch_small_mate(e, plo) && pages_seen_written(plo, WATCH_PAGE, since) == 1) return 1;
        return 0;
    }
    uint64_t end = e->addr + e->size, p1 = (e->addr + WATCH_PAGE - 1) & ~(WATCH_PAGE - 1), pe = end & ~(WATCH_PAGE - 1);
    uint64_t lo[3] = {e->addr, p1, pe >= p1 ? pe : end}, hi[3] = {p1 < end ? p1 : end, p1 < pe ? pe : p1, end};  // first page, inner pages, last page
    if (e->gpu_parts != 7 && e->looks < 600) {
        for (int i = 0; i < 3; i++) {
            if (lo[i] >= hi[i] || (e->gpu_parts >> i & 1)) continue;
            uint64_t n = hi[i] - lo[i] < WATCH_PAGE ? hi[i] - lo[i] : WATCH_PAGE;  // (a page of each part: an output is rewritten whole)
            uint64_t h = range_hash(lo[i], n);
            uint32_t g2;  // (asked again after the hash: a CPU store between the look and the hash is the CPU's; its stamp
                          //  stays newer than e->wgen, so the next look counts it)
            if (e->looks && h != e->seg_hash[i] && pages_seen_written(lo[i], n, since) == 0 && pages_cpu_written(lo[i], n, now, &g2) == 0) {
                e->gpu_parts |= (uint8_t)(1u << i);
                static int logged;
                if (logged++ < 200) LOG("[snap] %llx+%llu GPU-written (%s: its bytes changed with no CPU write)\n", (unsigned long long)e->addr,
                                        (unsigned long long)e->size, i == 0 ? "first page" : i == 1 ? "inner pages" : "last page");
            }
            e->seg_hash[i] = h;
        }
    }
    e->looks++;
    if (w != 1) return 0;
    watch_why = "a page wholly its own";
    if (lo[1] < hi[1] && pages_seen_written(lo[1], hi[1] - lo[1], since) == 1) return 1;  // (a page wholly its own)
    watch_why = "its first / last page, shared";
    if (e->looks < 3) return 0;  // (a new range: the GPU's first writes first)
    for (int i = 0; i < 3; i += 2) {  // its first and last page, shared with other memory
        if (lo[i] >= hi[i]) continue;
        bool inner = lo[1] < hi[1];
        if ((e->gpu_parts >> i & 1) || (e->gpu_parts & 2) || (!inner && (e->gpu_parts >> (2 - i) & 1))) continue;  // (the GPU's: a store there is a neighbour's)
        uint64_t plo = lo[i] & ~(WATCH_PAGE - 1);
        if (!watch_small_mate(e, plo) && pages_seen_written(plo, WATCH_PAGE, since) == 1) return 1;
    }
    return 0;  // (only pages shared with small parameter blocks, or GPU-written parts' neighbours, were written)
}

// The address a binder of [addr, addr+size) uses: the original or its copy (cs_slot: bound by a compute dispatch)
static uint64_t snap_storage(uint64_t addr, uint64_t size, bool cs_slot) {
    if (!snap_on() || !addr || !size || addr < HEAP_BASE || addr - HEAP_BASE + size > snap_base) return addr;
    if (size > SNAP_HALF / 2) {  // (the tile lists grow with the render resolution: ~1.2 MB at 7680x4320; a half holds two of these)
        static int logged;
        if (logged++ < 4) LOG("[vk] storage range %llx+%llu too large for a snapshot: read in place\n", (unsigned long long)addr, (unsigned long long)size);
        return addr;
    }
    if (kernel_heap_size() > snap_base) {  // (the game grew its heap into the ring: off from now on)
        static bool logged;
        if (!logged) { logged = true; LOG("[vk] storage snapshots off: the game's heap grew into the ring\n"); }
        snap_state = 0;
        return addr;
    }
    extern int nvn_pool_flags_at(uint64_t addr);
    int pf = nvn_pool_flags_at(addr);
    if (pf < 0 || (pf & 1)) return addr;  // (CPU_NO_ACCESS: static data, nothing to race with)
    rs_level_tick();
    extern uint64_t renderer_exec_frame(void);
    uint64_t f = renderer_exec_frame();
    rs_release_unused(f);
    // A draw's storage read from the game's per-frame pools (CPU_UNCACHED | GPU_UNCACHED, 0x12: the 64-byte per-object
    // blocks at changing addresses, hundreds a frame) is copied without an entry: a fresh range every frame filled the
    // table in a few minutes, and the table starting over remade every copy from its original - the exposure list's
    // GPU state with it (one dark frame per list buffer, see rs_copy_make). Its slot is free again at once: reused only
    // after the half is left and taken again (the wait in ring_take), as a remade copy's old slot.
    if (!cs_slot && (pf & 0x13) == 0x12 && size <= 65536) {
        uint64_t at = ring_take((size + 255) & ~255ull);
        if (!at) return addr;
        memcpy(swr_las_pointer(at), swr_las_pointer(addr), size);
        stat_snap_bytes += size;
        stat_snap_copies++;
        return at;
    }
    RangeState *e = NULL;
    for (int i = 0; i < nrs; i++) if (rs_tab[i].addr == addr && rs_tab[i].size == size) { e = &rs_tab[i]; break; }
    uint64_t c;
    if (!e) {
        int k = nrs;
        if (nrs >= rs_cap()) {  // table full: the entry bound longest ago makes room (never the whole table at once)
            k = 0;
            for (int i = 1; i < nrs; i++) if (rs_tab[i].frame < rs_tab[k].frame) k = i;
            rs_log(&rs_tab[k], "evicted (table full, bound longest ago)", cs_slot, f);
        } else nrs++;
        e = &rs_tab[k];
        memset(e, 0, sizeof *e);
        rs_store_frame[e - rs_tab] = 0;
        e->addr = addr, e->size = size, e->mode = RS_PROBE, e->level = rs_level_gen, e->frame = f;
        e->cs_bound = cs_slot;
        if (cs_slot) e->wclass = wclass_bit(snap_slot_class);
        if (!cs_slot) e->mode = RS_COPY, e->draw_bound = true;  // a draw's storage read: copied for good (see above)
        else if (watch_on()) {  // a compute-only range: in place; the first CPU write its pages' tracking shows makes it a copy
            e->mode = RS_PLACE;
            watch_check(e);  // (from now: the look stamps its pages)
            rs_log(e, "new: in place, CPU writes tracked", cs_slot, f);
            return addr;
        }
        // the probe frame (or the first copy): every binder this frame takes this copy (frame == f below); a probe's
        // decision is at the next frame's use, when a CPU rewrite can have happened
        c = rs_copy_make(e, range_hash(addr, size));
        if (!c) {  // (no copy possible now: the entry is dropped - not probed yet - and the range is created again next time)
            rs_log(e, "no copy now (the ring's other half is still in flight): in place this once", cs_slot, f);
            if (k != --nrs) { rs_tab[k] = rs_tab[nrs]; rs_store_frame[k] = rs_store_frame[nrs]; }  // (an evicted slot: the last entry moves in)
            return addr;
        }
        rs_log(e, cs_slot ? "new: probe" : "new: copy (a draw's storage read)", cs_slot, f);
        return c;
    }
    if (cs_slot) e->cs_bound = true; else e->draw_bound = true;
    if (e->frame == f) {  // (bound again this frame)
        if (cs_slot) e->wclass |= wclass_bit(snap_slot_class);
        if (e->mode == RS_PLACE && cs_slot) return addr;
        if (!cs_slot && e->mode != RS_COPY) {  // (a draw's storage read of a range probed / settled in place this frame: copied for good)
            e->mode = RS_COPY;
            rs_log(e, "-> copy (a draw's storage read)", cs_slot, f);
            c = rs_copy_make(e, range_hash(addr, size));
            return c ? c : addr;
        }
        if (e->copy) return e->copy;
        c = rs_copy_make(e, e->hash);
        return c ? c : addr;
    }
    // probe again on a new level or after 10 s unused - only the hash fallback's in-place ranges: a copied range stays
    // copied (a draw's storage read, a CPU store seen), a watched one just gets its pages armed again
    bool again = !watch_on() && e->mode == RS_PLACE && (e->level != rs_level_gen || f - e->frame > 600);
    if (e->mode == RS_PLACE && (e->level != rs_level_gen || f - e->frame > 8))  // (the watch's learning, again: the heap there may be reused)
        e->gpu_parts = 0, e->looks = 0, e->wclass = 0;
    if (cs_slot) e->wclass |= wclass_bit(snap_slot_class);  // (how its program uses the slot: the GPU's report)
    e->level = rs_level_gen;
    e->frame = f;
    if (!cs_slot && e->mode != RS_COPY) {  // a draw reads it as storage: copied for good (see above)
        e->mode = RS_COPY;
        rs_log(e, "-> copy (a draw's storage read)", cs_slot, f);
        c = rs_copy_make(e, range_hash(addr, size));
        return c ? c : addr;
    }
    if (e->mode == RS_PLACE && e->cs_bound && watch_on()) {  // (tracked: the OS's dirty bits decide, no hash)
        uint32_t since = e->wgen;
        if (watch_check(e) != 1) return addr;
        // A write once (an initialisation: BowWow's skinning buffers at his spawn) stays in place; writes that keep
        // coming (within 8 frames of the previous one) are the CPU rewriting it: copied from now on (renderer.m 1ea4b16)
        int k = (int)(e - rs_tab);
        if (!rs_store_frame[k] || f - rs_store_frame[k] > 8) { rs_store_frame[k] = f; return addr; }
        e->mode = RS_COPY;
        {   // (written on a page wholly its own: the CPU rewrites the range itself - its allocation's other ranges count its pages now)
            uint64_t p1 = (addr + WATCH_PAGE - 1) & ~(WATCH_PAGE - 1), pe = (addr + size) & ~(WATCH_PAGE - 1);
            e->rewrites = p1 < pe && pages_seen_written(p1, pe - p1, since) == 1;
        }
        {
            char why[160];
            snprintf(why, sizeof why, "-> copy (CPU writes keep coming on its own pages: %s; %s)", watch_why,  // (wclass: is it a GPU output?)
                     e->wclass & 1 ? "a program stores into it" : e->wclass == 2 ? "an input" : "use not known yet");
            rs_log(e, why, cs_slot, f);
        }
        c = rs_copy_make(e, range_hash(addr, size));
        return c ? c : addr;
    }
    if (e->mode == RS_PLACE && !again && e->cs_bound) return addr;
    uint64_t h = range_hash(addr, size);
    if (again && !e->draw_bound) {  // (a draw-read range stays a copy across levels)
        e->mode = RS_PROBE;
        rs_log(e, "probe again (level / unused)", cs_slot, f);
        c = rs_copy_make(e, h);
        return c ? c : addr;
    }
    switch (e->mode) {
    case RS_PLACE:  // (never a compute slot's: a change can only be the CPU's)
        if (h == e->hash) return addr;
        e->mode = RS_COPY;
        rs_log(e, "in place -> copy (changed later)", cs_slot, f);
        break;
    case RS_PROBE:  // the use after the probe: did the CPU touch the original meanwhile?
        if (h == e->hash) { e->mode = RS_PLACE; e->copy = e->pristine = 0; rs_log(e, "probe -> in place (unchanged)", cs_slot, f); return addr; }
        e->mode = RS_COPY;
        rs_log(e, "probe -> copy (the CPU rewrote it)", cs_slot, f);
        break;
    default:  // RS_COPY
        if (h == e->hash && e->copy) return e->copy;  // unchanged: the copy (maybe GPU-written: its state) is current
        break;
    }
    c = rs_copy_make(e, h);
    return c ? c : addr;
}

// (debug) LARECOMP_LOG_BINDS=1: guest memory the GPU reads in place, per frame (bytes bound; distinct ranges once),
// and the ranges of the previous frame whose contents the game rewrote by the time this frame is translated: with
// the frame fence deferred (overlap) the GPU may still read them - the racing data. kind: 0 vertex, 1 index,
// 2 storage (a draw's read), 3 compute slot.
static void bind_note(int kind, uint64_t addr, uint64_t size) {
    static int on = -1;
    if (on < 0) on = getenv("LARECOMP_LOG_BINDS") != NULL;
    if (!on || addr < HEAP_BASE || addr - HEAP_BASE + size > HEAP_MAX || size < 8) return;
    extern int nvn_pool_flags_at(uint64_t addr);
    enum { REC = 8192 };
    static struct { uint64_t addr, size, hash; uint8_t kind; } rec[REC];
    static int nrec;
    static uint64_t frame, all[4], uniq[4], wr[4];
    static uint32_t n[4];
    extern uint64_t renderer_exec_frame(void);
    uint64_t f = renderer_exec_frame();
    if (f != frame) {
        // the previous frame's ranges, rewritten since?
        uint64_t chg[4] = {0}, chgn[4] = {0};
        int shown = 0;
        for (int i = 0; i < nrec; i++) {
            if (range_hash(rec[i].addr, rec[i].size) == rec[i].hash) continue;
            chg[rec[i].kind] += rec[i].size; chgn[rec[i].kind]++;
            if (frame % 120 == 0 && shown++ < 12)
                LOG("[race] frame %llu %s %llx+%llu pool flags %#x\n", (unsigned long long)frame,
                    rec[i].kind == 0 ? "vertex" : rec[i].kind == 1 ? "index" : rec[i].kind == 2 ? "storage" : "compute",
                    (unsigned long long)rec[i].addr, (unsigned long long)rec[i].size, nvn_pool_flags_at(rec[i].addr));
        }
        if (frame % 120 == 0 || chgn[0] + chgn[1] + chgn[2] + chgn[3])
            LOG("[binds] frame %llu: vertex %llu KB (%llu KB distinct, %u binds), index %llu KB (%llu), storage %llu KB (%llu, %u), compute %llu KB (%llu) | in CPU-writable pools: %llu/%llu/%llu/%llu KB | rewritten since: vertex %llu KB/%llu, index %llu KB/%llu, storage %llu KB/%llu, compute %llu KB/%llu\n",
                (unsigned long long)frame, (unsigned long long)(all[0] >> 10), (unsigned long long)(uniq[0] >> 10), n[0], (unsigned long long)(all[1] >> 10), (unsigned long long)(uniq[1] >> 10),
                (unsigned long long)(all[2] >> 10), (unsigned long long)(uniq[2] >> 10), n[2], (unsigned long long)(all[3] >> 10), (unsigned long long)(uniq[3] >> 10),
                (unsigned long long)(wr[0] >> 10), (unsigned long long)(wr[1] >> 10), (unsigned long long)(wr[2] >> 10), (unsigned long long)(wr[3] >> 10),
                (unsigned long long)(chg[0] >> 10), (unsigned long long)chgn[0], (unsigned long long)(chg[1] >> 10), (unsigned long long)chgn[1],
                (unsigned long long)(chg[2] >> 10), (unsigned long long)chgn[2], (unsigned long long)(chg[3] >> 10), (unsigned long long)chgn[3]);
        nrec = 0; memset(all, 0, sizeof all); memset(uniq, 0, sizeof uniq); memset(n, 0, sizeof n); memset(wr, 0, sizeof wr);
        frame = f;
    }
    all[kind] += size; n[kind]++;
    for (int i = 0; i < nrec; i++) if (rec[i].addr == addr && rec[i].size == size) return;
    if (nrec == REC) return;
    rec[nrec].addr = addr; rec[nrec].size = size; rec[nrec].kind = (uint8_t)kind;
    rec[nrec].hash = range_hash(addr, size);
    nrec++;
    uniq[kind] += size;
    int pf = nvn_pool_flags_at(addr);
    if (pf < 0 || !(pf & 1)) wr[kind] += size;  // (distinct bytes in pools the CPU can write: what a snapshot would copy)
}

// Before a draw (stages 0 and 1: the slots the shader reads addresses of, si->ssbo_read) or a dispatch (stage 5: every
// bound slot): the stage's effective storage table, with the copies' addresses where a range is snapshotted. Every
// reader of the table in the draw / dispatch (drv_dedupe, cbuf_info, gmem_direct_pick, gmem_chunk_bind, gfast_prepare,
// vc_mark_sbufs) takes sbufs(stage); st.sbuf itself keeps the game's bindings (rehashed next frame).
static void snap_apply(int stage, uint32_t read_mask) {
    bool on = snap_on();
    for (int i = 0; i < 16; i++)
        if (st.sbuf[stage][i].addr && ((read_mask >> i) & 1)) bind_note(stage == 5 ? 3 : 2, st.sbuf[stage][i].addr, st.sbuf[stage][i].size);
    if (!on) { sb_eff_on = false; return; }
    sb_eff_on = true;
    memcpy(sb_eff[stage], st.sbuf[stage], sizeof sb_eff[stage]);
    for (int i = 0; i < 16; i++) {
        Range *r = &sb_eff[stage][i];
        if (!r->addr || !((read_mask >> i) & 1)) continue;
        snap_slot_class = stage == 5 ? cs_slot_class(st.program->stages[5].code_addr, st_cs_stores, i) : -1;
        r->addr = snap_storage(r->addr, r->size, stage == 5);
        snap_slot_class = -1;
    }
}

// The driver constants of a graphics stage (cbuf 0, size bytes): zero but for the stage's storage buffer table at
// base (16 bytes an entry: address low, high, size). Compared by the entries within size.
static VkSpan drv_dedupe(int stage, uint64_t size) {
    static struct { uint64_t seq, size; int stage; Range sb[16]; VkSpan span; } last[2];
    int slot = stage == 1;
    uint32_t base = 0x110 + 0x100 * (stage == 1 ? 4 : 0);
    int ne = size > base ? (int)((size - base + 15) / 16) : 0;
    if (ne > 16) ne = 16;
    uint64_t seq = vk_pending_seq();
    const Range *sb = sbufs(stage);  // (overlap: a snapshotted range's copy)
    if (last[slot].seq == seq && last[slot].size == size && last[slot].stage == stage &&
        !memcmp(last[slot].sb, sb, (size_t)ne * sizeof(Range))) {
        prof_cb_reused++;
        return last[slot].span;
    }
    uint32_t drv[0x800 / 4];
    memset(drv, 0, size);
    for (int i = 0; i < ne; i++) {  // (an entry may run past size: drv is 0x800 bytes, only size of them are copied)
        uint32_t *e = &drv[(base + 16 * i) / 4];
        e[0] = (uint32_t)sb[i].addr;
        e[1] = (uint32_t)(sb[i].addr >> 32);
        e[2] = (uint32_t)sb[i].size;
    }
    VkSpan s = vk_transient_copy(drv, size, 256);
    last[slot].seq = seq; last[slot].size = size; last[slot].stage = stage; last[slot].span = s;
    memcpy(last[slot].sb, sb, (size_t)ne * sizeof(Range));
    prof_cb_copied++;
    return s;
}

// Constant buffer k of a stage (renderer.m bind_cbufs), copied into transient memory.
static VkDescriptorBufferInfo cbuf_info(int stage, ShaderInfo *si, int k, uint32_t gx, uint32_t gy, uint32_t gz) {
    static const uint8_t zeros[0x10000];
    if (k == 0) {
        if (stage != 5 && cbuf_lean()) {  // (the size as below)
            uint64_t size = si->cbuf_size[0] > 0x800 ? 0x800 : (si->cbuf_size[0] ? si->cbuf_size[0] : 256);
            return ubo_span(drv_dedupe(stage, size), size);
        }
        uint32_t drv[0x800 / 4] = {0};
        const Range *sb = sbufs(stage);  // (overlap: a snapshotted range's copy)
        if (stage == 5) {
            drv[0x200 / 4] = gx; drv[0x204 / 4] = gy; drv[0x208 / 4] = gz;
            for (int i = 0; i < 16; i++) {
                uint32_t *u = &drv[(0x210 + 16 * i) / 4];
                u[0] = (uint32_t)st.ubuf[5][i].addr; u[1] = (uint32_t)(st.ubuf[5][i].addr >> 32); u[2] = (uint32_t)st.ubuf[5][i].size;
                uint32_t *e = &drv[(0x310 + 16 * i) / 4];
                e[0] = (uint32_t)sb[i].addr; e[1] = (uint32_t)(sb[i].addr >> 32); e[2] = (uint32_t)sb[i].size;
            }
        } else {
            uint32_t base = 0x110 + 0x100 * (stage == 1 ? 4 : 0);
            for (int i = 0; i < 16; i++) {
                uint32_t *e = &drv[(base + 16 * i) / 4];
                e[0] = (uint32_t)sb[i].addr;
                e[1] = (uint32_t)(sb[i].addr >> 32);
                e[2] = (uint32_t)sb[i].size;
            }
        }
        uint64_t size = si->cbuf_size[0] > sizeof drv ? sizeof drv : (si->cbuf_size[0] ? si->cbuf_size[0] : 256);
        if (size < 0x500 && stage == 5) size = 0x500;
        return ubo_span(copy_dedupe(stage == 5 ? DEDUPE_DRV_C : stage == 1 ? DEDUPE_DRV_F : DEDUPE_DRV_V, drv, size, 256), size);
    }
    if (k == 1) {  // compiler constants stored after the shader code
        NvnShaderStage *ss = &st.program->stages[stage];
        uint64_t size = ss->const_size ? ss->const_size : 16;
        if (size < si->cbuf_size[1]) size = si->cbuf_size[1];
        return ubo_span(guest_copy(ss->code_addr + ss->const_offset, size), size);  // (constant: shared per submission)
    }
    int idx = k - 3;  // cbuf_base
    Range r = (idx >= 0 && idx < 18) ? st.ubuf[stage][idx] : (Range){0, 0};
    uint64_t size = si->cbuf_size[k] ? si->cbuf_size[k] : 256;
    if (!r.addr) return ubo_span(vk_transient_copy(zeros, size, 256), size);
    if ((si->cbuf_dynamic & (1u << k)) && r.size) size = r.size > 0x10000 ? 0x10000 : r.size;
    if (size > r.size && r.size) size = r.size;
    if (size < 16) size = 16;
    // snapshot: later CPU writes must not leak in. Shared by the draws of one submission binding the same range:
    // within a command list nothing writes guest memory (no inline UpdateUniformBuffer: that writes through below
    // and drops the shared copies).
    // (lazy heap chunks) pointers in it import their chunks: scanned once per shared copy (LARECOMP_VK_NO_SCAN_ONCE=1:
    // at every draw, as before)
    {   // SwitchRecomp: a fragment pass whose constants start with a pixel size (1/w, 1/h, w, h) of a texture it reads that
        // is drawn larger than the game's size gets the real pixel size. MUA3's own SMAA (edge, weight and blend passes)
        // steps to its neighbours by cb3[0] = 1/1920, 1/1080: at 4K that was 2 pixels, its edge search jumped over the
        // 1-pixel ink lines and blended them in half the places (dotted, "unfinished" outlines). SWR_LAS_RT_METRICS=0: off.
        static int metrics = -1;
        if (metrics < 0) { const char *e = getenv("SWR_LAS_RT_METRICS"); metrics = !e || atoi(e) != 0; }
        const float *f = (const float *)swr_las_pointer(r.addr);
        if (metrics && stage == 1 && size >= 16 && f[2] >= 64 && f[3] >= 64 && f[2] <= 16384 && f[3] <= 16384 &&
            fabsf(f[0] * f[2] - 1) < 1e-3f && fabsf(f[1] * f[3] - 1) < 1e-3f) {
            for (int i = 0; i < si->ntex; i++) {
                NvnTexture *t = shader_texture_object(stage, &si->tex[i]);
                float sx = 1, sy = 1;
                if (!t || t->width != (uint32_t)lroundf(f[2]) || t->height != (uint32_t)lroundf(f[3])) continue;
                renderer_texture_scale(t, &sx, &sy);
                if (sx == 1 && sy == 1) continue;
                float c[4] = {f[0] / sx, f[1] / sy, f[2] * sx, f[3] * sy};
                VkSpan s = vk_transient(size, 256);
                memcpy(s.ptr, f, size);
                memcpy(s.ptr, c, sizeof c);
                static int told;
                if (told++ < 4) LOG("[vk] pass fs %016llx: pixel size of %gx%g given at %gx%g\n", (unsigned long long)g_cur_fs_hash, f[2], f[3], c[2], c[3]);
                return ubo_span(s, size);
            }
        }
    }
    static int scan_once = -1;
    if (scan_once < 0) scan_once = getenv("LARECOMP_VK_NO_SCAN_ONCE") == NULL;
    if (gc_lazy && si->uses_gmem && scan_once) return ubo_span(guest_copy_ex(r.addr, size, true), size);
    if (gc_lazy && si->uses_gmem) gc_scan_pointers((const uint32_t *)swr_las_pointer(r.addr), size);
    return ubo_span(guest_copy(r.addr, size), size);
}

// Global memory (shader LDG/STG, maxwell_gmem_base = HEAP_BASE): the guest heap imported as a GPU buffer
// (VK_EXT_external_memory_host), zero-copy like metal.m's g_guest_buffer, so compute results land in guest
// memory. The import pins its pages, so it covers only the heap the game set up (SetHeapSize), made on first use.
// LARECOMP_VK_NO_GMEM=1: no import, reads return zero.
static VkBuffer gmem_buf;
static VkDeviceMemory gmem_mem;
static uint64_t gmem_size;

// Host memory [host, host + size) as a buffer (VK_EXT_external_memory_host; page-aligned). The allocation's result:
// out of memory tells whole_import_probe_oom to go lazy.
static VkResult host_import_ptr(void *host, uint64_t size, VkBuffer *out_buf, VkDeviceMemory *out_mem, bool bda) {
    PFN_vkGetMemoryHostPointerPropertiesEXT props =
        (PFN_vkGetMemoryHostPointerPropertiesEXT)vkGetDeviceProcAddr(g_vk.dev, "vkGetMemoryHostPointerPropertiesEXT");
    VkMemoryHostPointerPropertiesEXT mp = {.sType = VK_STRUCTURE_TYPE_MEMORY_HOST_POINTER_PROPERTIES_EXT};
    if (!props || props(g_vk.dev, VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT, host, &mp) != VK_SUCCESS || !mp.memoryTypeBits)
        return VK_ERROR_INITIALIZATION_FAILED;
    VkImportMemoryHostPointerInfoEXT imp = {.sType = VK_STRUCTURE_TYPE_IMPORT_MEMORY_HOST_POINTER_INFO_EXT,
                                            .handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT, .pHostPointer = host};
    VkMemoryAllocateFlagsInfo fl = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO, .pNext = &imp, .flags = VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT};
    VkMemoryAllocateInfo ai = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .pNext = bda ? (void *)&fl : (void *)&imp, .allocationSize = size,
                               .memoryTypeIndex = (uint32_t)__builtin_ctz(mp.memoryTypeBits)};
    VkDeviceMemory mem;
    VkResult r = vkAllocateMemory(g_vk.dev, &ai, NULL, &mem);
    if (r != VK_SUCCESS) return r;
    VkExternalMemoryBufferCreateInfo eb = {.sType = VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_BUFFER_CREATE_INFO,
                                           .handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT};
    VkBufferCreateInfo bi = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .pNext = &eb, .size = size,
                             .usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT |
                                      VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT |
                                      VK_BUFFER_USAGE_UNIFORM_TEXEL_BUFFER_BIT | (bda ? VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT : 0)};
    VkBuffer buf;
    r = vkCreateBuffer(g_vk.dev, &bi, NULL, &buf);
    if (r != VK_SUCCESS) { vkFreeMemory(g_vk.dev, mem, NULL); return r; }
    r = vkBindBufferMemory(g_vk.dev, buf, mem, 0);
    if (r != VK_SUCCESS) { vkDestroyBuffer(g_vk.dev, buf, NULL); vkFreeMemory(g_vk.dev, mem, NULL); return r; }
    *out_buf = buf;
    *out_mem = mem;
    return VK_SUCCESS;
}
// Heap bytes [off, off + size) as a buffer (a page-aligned range of the mapped heap).
static bool host_import(uint64_t off, uint64_t size, VkBuffer *out_buf, VkDeviceMemory *out_mem, bool bda) {
    return host_import_ptr(swr_las_pointer(HEAP_BASE + off), size, out_buf, out_mem, bda) == VK_SUCCESS;
}

// One import of the whole heap, tried once at the start where it should fit but not by much (device.c
// whole_import_fits: g_vk.heap_probe): HEAP_MAX of scratch host memory imported and used by one submission, then
// freed. True: it ran out of memory (the import or the submission: issue #205's driver took the import and failed
// the first submission), and the heap is imported in lazy chunks instead - decided here, at device creation (vk_exec_init),
// before any shader is translated or the game starts. Costs: the import pins HEAP_MAX of RAM for a moment (well under a
// second). Any other failure: logged, and the heap is imported as one buffer as before.
// LARECOMP_VK_SIM_HEAP_OOM=1: the probe runs, then reports out of memory (tests the fallback on any GPU).
static bool whole_import_probe_oom(void) {
    const uint64_t size = HEAP_MAX, align = 64 << 10;  // (minImportedHostPointerAlignment: 4 KB here, 64 KB at most)
    const char *sim = getenv("LARECOMP_VK_SIM_HEAP_OOM");
    rec_drain();  // (the queue below is the recorder's: idle and empty while this runs)
    uint64_t t0 = plat_now_ns();
    VkResult r = VK_ERROR_OUT_OF_HOST_MEMORY;
    const char *step = "host memory";
    void *raw = malloc(size + align);
    VkBuffer buf = VK_NULL_HANDLE;
    VkDeviceMemory mem = VK_NULL_HANDLE;
    VkCommandPool pool = VK_NULL_HANDLE;
    VkFence fence = VK_NULL_HANDLE;
    if (raw) {
        step = "import";
        r = host_import_ptr((void *)(((uintptr_t)raw + align - 1) & ~(uintptr_t)(align - 1)), size, &buf, &mem, false);
    }
    if (r == VK_SUCCESS) {  // a submission that uses it: where the driver makes it resident
        step = "submission";
        VkCommandPoolCreateInfo pi = {.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, .queueFamilyIndex = g_vk.qfam};
        VkFenceCreateInfo fi = {.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
        VkCommandBuffer cb = VK_NULL_HANDLE;
        r = vkCreateCommandPool(g_vk.dev, &pi, NULL, &pool);
        if (r == VK_SUCCESS) r = vkCreateFence(g_vk.dev, &fi, NULL, &fence);
        if (r == VK_SUCCESS) {
            VkCommandBufferAllocateInfo ci = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, .commandPool = pool,
                                              .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 1};
            r = vkAllocateCommandBuffers(g_vk.dev, &ci, &cb);
        }
        if (r == VK_SUCCESS) {
            VkCommandBufferBeginInfo bi = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
                                           .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
            vkBeginCommandBuffer(cb, &bi);
            vkCmdFillBuffer(cb, buf, 0, 256, 0);         // (zeros into zeroed memory: the start and the end of it)
            vkCmdFillBuffer(cb, buf, size - 256, 256, 0);
            r = vkEndCommandBuffer(cb);
        }
        if (r == VK_SUCCESS) {
            VkCommandBufferSubmitInfo cbs = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO, .commandBuffer = cb};
            VkSubmitInfo2 si = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO_2, .commandBufferInfoCount = 1, .pCommandBufferInfos = &cbs};
            r = vkQueueSubmit2(g_vk.queue, 1, &si, fence);
            if (r == VK_SUCCESS) r = vkWaitForFences(g_vk.dev, 1, &fence, VK_TRUE, 10000000000ull);
        }
    }
    if (r == VK_ERROR_DEVICE_LOST) vk_devlost_dump();
    if (fence) vkDestroyFence(g_vk.dev, fence, NULL);
    if (pool) vkDestroyCommandPool(g_vk.dev, pool, NULL);
    if (buf) vkDestroyBuffer(g_vk.dev, buf, NULL);
    if (mem) vkFreeMemory(g_vk.dev, mem, NULL);
    free(raw);
    bool oom = r == VK_ERROR_OUT_OF_DEVICE_MEMORY || r == VK_ERROR_OUT_OF_HOST_MEMORY;
    if (r == VK_SUCCESS && sim && atoi(sim)) { oom = true; r = VK_ERROR_OUT_OF_DEVICE_MEMORY; step = "simulated (LARECOMP_VK_SIM_HEAP_OOM)"; }
    unsigned ms = (unsigned)((plat_now_ns() - t0) / 1000000);
    if (oom)
        LOG("[vk] guest heap: one import of %llu MB ran out of memory (%s, error %d, %u ms): falling back to chunks "
            "imported as the game binds them\n", (unsigned long long)(size >> 20), step, r, ms);
    else if (r != VK_SUCCESS)
        LOG("[vk] guest heap: one import of %llu MB failed to test (%s, error %d, %u ms): one buffer as before\n",
            (unsigned long long)(size >> 20), step, r, ms);
    else
        LOG("[vk] guest heap: one import of %llu MB works here (%u ms)\n", (unsigned long long)(size >> 20), ms);
    return oom;
}

static bool gmem_import(uint64_t size) {
    VkBuffer buf;
    VkDeviceMemory mem;
    if (!host_import(0, size, &buf, &mem, false)) return false;
    if (gmem_buf) vk_defer_buffer(gmem_buf, gmem_mem);  // the heap grew: the pending submission may still use the old import
    gmem_buf = buf;
    gmem_mem = mem;
    gmem_size = size;
    LOG("[vk] guest heap imported for shader global memory: %llu MB\n", (unsigned long long)(size >> 20));
    return true;
}

// Linux, AMD (RADV): the import above is a userptr buffer, and amdgpu checks every page of a userptr buffer again on
// each submission - 3.2 GB of heap, ~45 ms of driver time a frame on a ROG Ally X, Steam Deck, Radeon laptops (issues
// #40, #51). Here the heap is instead allocated by the driver (cached system memory, exported as a dma-buf) and that
// memory is mapped at HEAP_BASE before the game starts, so the GPU sees an ordinary buffer. Called from boot (main.c)
// on the main thread before any guest thread exists; a reboot frees it with gmem_buf (vk_exec_reset) and the guest
// window's reset unmaps it, so the next boot gets fresh zeroed memory. Costs: the whole HEAP_MAX is committed once the
// GPU first uses it, and Linux write tracking can't watch this mapping (the heap is then re-checked like on Beta 4).
// Nothing writes the heap before boot (the start screen doesn't use guest memory): the mapping replaces it unseen.
// The mapping: where the driver has VK_EXT_map_memory_placed (RADV, Mesa 24.1+), it maps the memory at HEAP_BASE
// itself, through its own DRM file as for any vkMapMemory. Else the memory is exported as a dma-buf and that is
// mmapped there - which some systems refuse (issue #92: RX 6800 XT, Mesa 25.0.7, "Permission denied"), and then
// the whole heap was a userptr import again.
// Default on for RADV; LARECOMP_VK_HEAP_DMABUF=0 off, =1 on any Linux driver with dma-buf export or placed maps.
// LARECOMP_VK_HEAP_PLACED=0: the dma-buf mapping even where placed maps exist (tests).
#ifdef __linux__
static bool gmem_dmabuf;  // the heap is the driver's memory mapped at HEAP_BASE
static bool gmem_placed;  // ... by the driver (vkMapMemory2KHR, placed): unmapped through it at a reboot

// The driver maps `mem` (HEAP_MAX, one allocation) at HEAP_BASE. NULL, or why not; HEAP_BASE is ordinary guest
// memory again after a failure.
static const char *heap_map_placed(VkDeviceMemory mem) {
#ifndef VK_EXT_map_memory_placed
    (void)mem;
    return "built without VK_EXT_map_memory_placed";  // (g_vk.map_placed is never set then)
#else
    PFN_vkMapMemory2KHR map2 = (PFN_vkMapMemory2KHR)vkGetDeviceProcAddr(g_vk.dev, "vkMapMemory2KHR");
    PFN_vkUnmapMemory2KHR unmap2 = (PFN_vkUnmapMemory2KHR)vkGetDeviceProcAddr(g_vk.dev, "vkUnmapMemory2KHR");
    if (!map2 || !unmap2) return "no vkMapMemory2KHR";
    // First mapped anywhere, to know the driver can map it at all: a placed map replaces what's at HEAP_BASE before
    // the driver's own mmap can fail
    VkMemoryMapInfoKHR mi = {.sType = VK_STRUCTURE_TYPE_MEMORY_MAP_INFO_KHR, .memory = mem, .offset = 0, .size = VK_WHOLE_SIZE};
    VkMemoryUnmapInfoKHR ui = {.sType = VK_STRUCTURE_TYPE_MEMORY_UNMAP_INFO_KHR, .memory = mem};
    void *p = NULL;
    if (map2(g_vk.dev, &mi, &p) != VK_SUCCESS || !p) return "the driver can't map it";
    unmap2(g_vk.dev, &ui);
    VkMemoryMapPlacedInfoEXT pl = {.sType = VK_STRUCTURE_TYPE_MEMORY_MAP_PLACED_INFO_EXT, .pPlacedAddress = swr_las_pointer(HEAP_BASE)};
    mi.flags = VK_MEMORY_MAP_PLACED_BIT_EXT;
    mi.pNext = &pl;
    p = NULL;
    VkResult r = map2(g_vk.dev, &mi, &p);
    if (r == VK_SUCCESS && p == swr_las_pointer(HEAP_BASE)) return NULL;
    if (r == VK_SUCCESS) unmap2(g_vk.dev, &ui);
    // (the old mapping may be gone: plain zeroed memory again, registered for write tracking like a reboot's)
    if (!plat_reset_guest(HEAP_BASE, HEAP_BASE + HEAP_MAX)) FATAL("cannot restore the guest heap mapping\n");
    return "the driver's placed mapping failed";
#endif
}

// The driver memory heap at a reboot (vk_exec_reset, GPU idle, guest threads stopped): the driver's mapping is left
// as a reserved range (or unmapped), then HEAP_BASE gets fresh zeroed guest memory at once, so no hole is left in the
// guest window until the window's reset.
static void heap_unmap_placed(void) {
    if (!gmem_placed) return;
    PFN_vkUnmapMemory2KHR unmap2 = (PFN_vkUnmapMemory2KHR)vkGetDeviceProcAddr(g_vk.dev, "vkUnmapMemory2KHR");
    VkMemoryUnmapInfoKHR ui = {.sType = VK_STRUCTURE_TYPE_MEMORY_UNMAP_INFO_KHR, .memory = gmem_mem,
                               .flags = 0};
#ifdef VK_EXT_map_memory_placed
    if (g_vk.unmap_reserve) ui.flags = VK_MEMORY_UNMAP_RESERVE_BIT_EXT;
#endif
    if (unmap2) unmap2(g_vk.dev, &ui);
    gmem_placed = false;
}

static bool guest_heap_dmabuf(void) {
    if (gmem_buf || !g_vk.dev || !(g_vk.dmabuf || g_vk.map_placed) || getenv("LARECOMP_VK_NO_GMEM")) return false;
    const char *e = getenv("LARECOMP_VK_HEAP_DMABUF");
    if (e ? !atoi(e) : !strstr(g_vk.props.deviceName, "RADV")) return false;
    const uint64_t size = HEAP_MAX;
    VkPhysicalDeviceMemoryProperties mp;
    vkGetPhysicalDeviceMemoryProperties(g_vk.phys, &mp);
    const VkMemoryPropertyFlags want = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT |
                                       VK_MEMORY_PROPERTY_HOST_CACHED_BIT;  // (cached: the game's CPU work runs in it)
    int type = -1, largest_type = -1;
    uint64_t largest = 0;  // (the largest heap with a cached host-visible type, for the log when none is big enough)
    for (uint32_t i = 0; i < mp.memoryTypeCount && type < 0; i++) {
        if ((mp.memoryTypes[i].propertyFlags & want) != want) continue;
        uint64_t hs = mp.memoryHeaps[mp.memoryTypes[i].heapIndex].size;
        if (hs >= size) type = (int)i;
        else if (hs > largest) largest = hs, largest_type = (int)i;
    }
    // A heap's size is how the driver splits what the kernel lets the GPU map (RADV on an APU: part of GTT is reported
    // as device-local), not a limit of one allocation: the largest cached heap is tried anyway (a ROG Ally: 3305 MB for
    // 3328; a Steam Deck: 3072), and a refused allocation falls back below as before.
    if (type < 0 && largest_type >= 0) {
        LOG("[vk] heap as driver memory: the cached system memory heap (%llu MB) is smaller than the guest heap (%llu MB); "
            "trying it anyway\n", (unsigned long long)(largest >> 20), (unsigned long long)(size >> 20));
        type = largest_type;
    }
    if (type < 0) {
        if (largest)  // (Steam Deck: a 3072 MB system heap)
            LOG("[vk] heap as driver memory: the driver's cached system memory heap (%llu MB) is smaller than the guest heap "
                "(%llu MB)\n", (unsigned long long)(largest >> 20), (unsigned long long)(size >> 20));
        else LOG("[vk] heap as driver memory: no cached host-visible memory type\n");
        return false;
    }
    VkExternalMemoryBufferCreateInfo eb = {.sType = VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_BUFFER_CREATE_INFO,
                                           .handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT};
    VkBufferCreateInfo bi = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .pNext = &eb, .size = size,
                             .usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT |
                                      VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT};
    const char *pe = getenv("LARECOMP_VK_HEAP_PLACED");
    bool placed = g_vk.map_placed && (!pe || atoi(pe));
    if (!placed && !g_vk.dmabuf) { LOG("[vk] heap as driver memory: no way to map it here\n"); return false; }
    bi.pNext = placed ? NULL : &eb;  // (an exportable buffer only for the dma-buf mapping)
    VkBuffer buf;
    if (vkCreateBuffer(g_vk.dev, &bi, NULL, &buf) != VK_SUCCESS) { LOG("[vk] heap as driver memory: buffer failed\n"); return false; }
    VkMemoryRequirements req;
    vkGetBufferMemoryRequirements(g_vk.dev, buf, &req);
    if (!(req.memoryTypeBits & (1u << type))) {
        LOG("[vk] heap as driver memory: memory type %d not allowed for the buffer\n", type);
        vkDestroyBuffer(g_vk.dev, buf, NULL);
        return false;
    }
    if (req.size != size) {  // (the mapping must cover exactly the heap: guest memory follows it)
        LOG("[vk] heap as driver memory: the allocation would be %llu bytes, not %llu\n", (unsigned long long)req.size,
            (unsigned long long)size);
        vkDestroyBuffer(g_vk.dev, buf, NULL);
        return false;
    }
    VkMemoryDedicatedAllocateInfo ded = {.sType = VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO, .buffer = buf};
    VkExportMemoryAllocateInfo ex = {.sType = VK_STRUCTURE_TYPE_EXPORT_MEMORY_ALLOCATE_INFO, .pNext = &ded,
                                     .handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT};
    VkMemoryAllocateInfo ai = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .pNext = placed ? (void *)&ded : (void *)&ex,
                               .allocationSize = req.size, .memoryTypeIndex = (uint32_t)type};
    VkDeviceMemory mem;
    VkResult r = vkAllocateMemory(g_vk.dev, &ai, NULL, &mem);
    if (r != VK_SUCCESS) { LOG("[vk] heap as driver memory: allocation failed (%d)\n", r); vkDestroyBuffer(g_vk.dev, buf, NULL); return false; }
    const char *why = NULL;
    if (placed) {
        why = vkBindBufferMemory(g_vk.dev, buf, mem, 0) != VK_SUCCESS ? "binding failed" : heap_map_placed(mem);
        if (why) {
            LOG("[vk] heap as driver memory: placed mapping at %llx failed (%s): the heap is shared as before\n",
                (unsigned long long)HEAP_BASE, why);
            vkDestroyBuffer(g_vk.dev, buf, NULL);
            vkFreeMemory(g_vk.dev, mem, NULL);
            return false;
        }
        gmem_placed = true;
        goto mapped;
    }
    PFN_vkGetMemoryFdKHR get_fd = (PFN_vkGetMemoryFdKHR)vkGetDeviceProcAddr(g_vk.dev, "vkGetMemoryFdKHR");
    VkMemoryGetFdInfoKHR fi = {.sType = VK_STRUCTURE_TYPE_MEMORY_GET_FD_INFO_KHR, .memory = mem,
                               .handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT};
    int fd = -1;
    if (!get_fd || get_fd(g_vk.dev, &fi, &fd) != VK_SUCCESS || fd < 0) why = "no dma-buf for it";
    // First mapped anywhere, to know the driver lets it be mapped at all: MAP_FIXED unmaps what's at HEAP_BASE before
    // the driver is asked, so a refusal there would leave the heap unmapped (review of 2c27f3d)
    if (!why) {
        void *probe = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
        if (probe == MAP_FAILED) why = strerror(errno);
        else munmap(probe, size);
        if (probe == MAP_FAILED) LOG("[vk] heap as driver memory: the dma-buf can't be mapped (%s)\n", why);
    }
    if (!why && mmap(swr_las_pointer(HEAP_BASE), size, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_FIXED, fd, 0) !=
                    swr_las_pointer(HEAP_BASE)) {
        why = strerror(errno);
        // (the old mapping is gone: plain zeroed memory again, registered for write tracking like a reboot's)
        if (!plat_reset_guest(HEAP_BASE, HEAP_BASE + size)) FATAL("cannot restore the guest heap mapping\n");
    }
    if (fd >= 0) close(fd);  // (the mapping keeps the dma-buf)
    VkResult br = why ? VK_SUCCESS : vkBindBufferMemory(g_vk.dev, buf, mem, 0);
    if (!why && br != VK_SUCCESS) {
        why = "binding failed";
        if (!plat_reset_guest(HEAP_BASE, HEAP_BASE + size)) FATAL("cannot restore the guest heap mapping\n");
    }
    if (why) {
        LOG("[vk] heap as driver memory: mapping at %llx failed (%s): the heap is shared as before\n",
            (unsigned long long)HEAP_BASE, why);
        vkDestroyBuffer(g_vk.dev, buf, NULL);
        vkFreeMemory(g_vk.dev, mem, NULL);
        return false;
    }
mapped:;
    // the game expects a zeroed heap; the kernel hands out zeroed pages, but 8 spread pages are checked to be sure
    static const uint8_t zero_page[4096];
    for (int i = 0; i < 8; i++)
        if (memcmp(swr_las_pointer(HEAP_BASE + size / 8 * i), zero_page, sizeof zero_page)) {
            LOG("[vk] heap as driver memory: not zeroed, clearing it\n");
            memset(swr_las_pointer(HEAP_BASE), 0, size);
            break;
        }
    gmem_buf = buf;
    gmem_mem = mem;
    gmem_size = size;
    gmem_dmabuf = true;
    LOG("[vk] guest heap as driver memory (%s, memory type %d): %llu MB at %llx - all of it is held in system memory "
        "once the GPU first uses it\n", gmem_placed ? "placed map" : "dma-buf", type, (unsigned long long)(size >> 20), (unsigned long long)HEAP_BASE);
    return true;
}
#endif

// The guest heap's GPU memory on Linux: the driver's own (above) where it can be, else host-pointer imports - the
// whole heap (gmem_import) or 16 MB chunks as draws first bind them (gc_lazy: RADV without the dma-buf heap, Steam
// Deck; GPUs whose storage buffers can't span the heap). On Mesa's drivers every such import is a userptr buffer, and
// page write tracking (platform/linux.c: userfaultfd write protection, PAGEMAP_SCAN) changes the protection of pages
// inside them: each tracking query over vertex or texture memory is an MMU-notifier invalidation of the imports it
// overlaps, so the kernel driver waits for the GPU to finish with them and checks their pages again at the next
// submission (amdgpu; the CPU and GPU stop overlapping - Steam Deck, issue #181: 30 fps on Beta 4, 20 with tracking
// over the whole-heap import). Chunks only make the re-check smaller, not the wait. So with any userptr import,
// tracking is off, as on Beta 4 (the vertex cache and the texture checks go without it). NVIDIA's own driver pins
// the pages instead and keeps it. Decided here, at boot, before any query protected a page. LARECOMP_WRITE_TRACKING=1:
// on anyway.
static bool gmem_userptr;  // the heap is imported by host pointer: userptr (vertex cache default, vcache_lookup)
static bool heap_is_userptr(void) { return gmem_userptr; }  // (the storage write watch: off over a userptr import)
static const char *heap_tracking_reason(void) {  // (overlap_on: why there is no page write tracking here)
    if (gmem_userptr) return "the guest heap is a userptr import, which the OS can't track";
#ifdef __linux__
    if (gmem_dmabuf) return "the guest heap is driver memory (dma-buf), which the OS can't track";
    return "no userfaultfd write tracking or PAGEMAP_SCAN (Linux 6.7+)";
#else
    return "the guest window has no write watch";
#endif
}
// The whole heap as one userptr import (not chunks) on AMD: each submission has amdgpu check all of its pages
static bool heap_whole_userptr(void) { return gmem_userptr && !gc_lazy && g_vk.props.vendorID == 0x1002; }

void backend_guest_heap_prepare(void) {
    gmem_userptr = false;
#ifdef __linux__
    guest_heap_dmabuf();
#endif
    if (!g_vk.dev) return;
    gmem_chunk_shift();  // (the chunk / lazy decision, before the first draw binds anything)
#ifdef __linux__
    // driver memory: write tracking can't watch that mapping (its queries over the heap would fail; PAGEMAP_SCAN
    // refuses a range without userfaultfd write protection), so it's off there too
    if (gmem_dmabuf) {
        plat_write_tracking_off("the guest heap is driver memory");
        plat_soft_write_tracking(HEAP_BASE, HEAP_BASE + HEAP_MAX);  // (no userptr: a protection change is the CPU's alone)
        return;
    }
    if (!g_vk.host_import || getenv("LARECOMP_VK_NO_GMEM") || g_vk.props.vendorID == 0x10DE) return;
    gmem_userptr = true;
    plat_write_tracking_off(gc_lazy ? "the guest heap is imported in userptr chunks" : "the guest heap is a userptr import");
#endif
}

static uint64_t gmem_tried;  // heap size the import was last attempted for (gmem_info imports / re-imports)

static VkDescriptorBufferInfo gmem_info(void) {
    static int off = -1;
    if (off < 0) off = getenv("LARECOMP_VK_NO_GMEM") != NULL || !g_vk.host_import || gc_lazy;  // (lazy: chunks instead)
    uint64_t want = gmem_heap_size();
    if (!off && want > gmem_size && !gmem_import(want)) {
        LOG("[vk] guest heap import failed (%llu MB): shader global memory reads return zero\n", (unsigned long long)(want >> 20));
        off = 1;
    }
    if (gmem_buf) return (VkDescriptorBufferInfo){gmem_buf, 0, gmem_size};
    static uint32_t zero[1024];
    VkSpan s = vk_transient_copy(zero, sizeof zero, 256);
    return (VkDescriptorBufferInfo){s.buf, s.off, sizeof zero};
}

// ---- the guest heap for shaders in chunks (shader.h maxwell_gmem_chunk_shift)
// Chunks for two reasons:
// - a GPU whose storage buffers can't span HEAP_MAX (maxStorageBufferRange: 1 GB on Intel): binding one range past
//   that limit is out of spec, and the UHD 630's driver then read garbage beyond 1 GB: dark lighting, black objects
//   (issue #8). Lazy chunks as below (device.c lazy_heap_predicted); where they aren't possible (or with
//   LARECOMP_VK_GMEM_LAZY=0), windows of the one imported heap, one binding each;
// - lazy import (gmem_lazy): on Linux/AMD the import is a userptr buffer and amdgpu checks every page of such a buffer
//   again on each submission - 3.2 GB of heap, ~45 ms of driver time a frame (issues #40, #51). The dma-buf heap
//   (guest_heap_dmabuf) avoids that, but needs a cached host-visible memory type that can hold HEAP_MAX, and APUs
//   have none (Steam Deck: a 3072 MB system heap; Ryzen 3200G: 3172 MB, so the 3220 MB import is also over its GTT
//   budget: issues #40, #92). The GPU itself reads only a little of the heap in place: 73 MB over a four-area tour
//   (vertex and index data 67 MB, storage buffers 9 MB), 15-28 MB a frame, scattered over the whole 3.25 GB (measured
//   on the Metal backend, which binds the same ranges). So each 16 MB chunk is imported on its own when a draw or
//   dispatch first binds a range in it (23 chunks, 368 MB, over that tour), and only the imported chunks exist for the
//   driver to check: a fraction of the pages, under the GTT budget, and still the game's own memory (nothing to copy
//   back). Vertex and index data bind their chunk directly; shaders (LDG/STG) take the chunk's device address and
//   size from a table (GChunks, rewritten when a chunk is imported) and go through a buffer reference after a bounds
//   check: a chunk not imported has size 0, the access reads 0 / drops the store, and the shader counts it in GMiss
//   with the lowest word index hit: such a chunk (a pointer the game keeps in a uniform buffer, which no bind told us
//   about) is imported for the next frame, and the count is in the stats (after a chunk's first use it should stay 0).
//   Buffer device addresses are enabled only where this mode will be used (device.c lazy_heap_predicted): on RADV
//   they put every allocation on the driver's global BO list.
//   Default on RADV when the dma-buf heap doesn't apply, wherever one storage buffer can't span the heap and where the
//   system memory heap (or its budget) can't hold one import of it (8 GB laptops: issue #205), and where one import
//   was tried at the start and ran out of memory (whole_import_probe_oom; LARECOMP_VK_SIM_HEAP_OOM=1 simulates it);
//   LARECOMP_VK_GMEM_LAZY=1 anywhere (tests), =0 off.
// LARECOMP_VK_GMEM_CHUNK_MB=<n> forces chunks of n MB (a power of two, 1 GB at most), =0 one buffer.
#define GC_MAX GMEM_CHUNKS_MAX
static struct {
    VkBuffer buf;
    VkDeviceMemory mem;
    uint64_t size, addr;  // (addr: the chunk's device address, lazy mode)
} gc[GC_MAX];
static int gc_n;             // chunks over HEAP_MAX
static uint32_t gc_shift;    // 0: one buffer
static bool gc_lazy;         // imports per chunk (else windows of gmem_buf)
static VkBuffer gc_dummy, gc_miss_buf;
static VmaAllocation gc_dummy_mem, gc_miss_mem;
static uint32_t *gc_miss;    // GMiss, host-visible: per chunk, accesses that found no chunk, then the lowest word index
static VkDescriptorSetLayout gc_layout;
static VkDescriptorSet gc_set;
static uint64_t gc_set_seq;
static uint32_t gc_gen, gc_set_gen;  // (gen: bumped when a chunk is imported; the set is rebuilt per submission and gen)
static int gc_scanned;                // chunks imported for a pointer found in a uniform buffer
static uint8_t gc_remembered[GC_MAX]; // chunks shaders reached without a bind (a miss, a pointer): imported again after a reboot
                                      // and, through cache/gmem_chunks.txt, at the next start (a machine misses a chunk once)
static bool gc_file_loaded;
static uint64_t gc_remembered_heap;   // the heap size the remembered chunks were imported at this boot (0: not yet)

// cache/gmem_chunks.txt: one heap byte offset (hex) per line of a chunk shaders reached without a bind. Offsets, not
// chunk numbers: the chunk size depends on the GPU. Loaded once, into gc_remembered; written whenever one is added.
static void gc_remembered_load(void) {
    if (gc_file_loaded) return;
    gc_file_loaded = true;
    FILE *f = fopen("cache/gmem_chunks.txt", "r");
    if (!f) return;
    char line[64];
    int n = 0;
    while (fgets(line, sizeof line, f)) {
        unsigned long long off = strtoull(line, NULL, 16);
        int k = (int)(off >> gc_shift);
        if (k >= 0 && k < gc_n && !gc_remembered[k]) { gc_remembered[k] = 1; n++; }
    }
    fclose(f);
    if (n) LOG("[vk] guest heap: %d chunks shaders reached without a bind last time (cache/gmem_chunks.txt): imported at the start\n", n);
}
static void gc_remembered_save(void) {
    mkdir("cache", 0755);
    FILE *f = fopen("cache/gmem_chunks.txt.tmp", "w");
    if (!f) return;
    for (int k = 0; k < gc_n; k++)
        if (gc_remembered[k]) fprintf(f, "%llx\n", (unsigned long long)((uint64_t)k << gc_shift));
    fclose(f);
    remove("cache/gmem_chunks.txt");
    rename("cache/gmem_chunks.txt.tmp", "cache/gmem_chunks.txt");
}
static void gc_remember(int k) {
    if (gc_remembered[k]) return;
    gc_remembered[k] = 1;
    gc_remembered_save();
}
static int gc_imported;
static uint64_t gc_imported_bytes, stat_gc_misses;

static bool gmem_lazy(void) {
    static int lazy = -1;
    if (lazy >= 0) return lazy;
    lazy = g_vk.lazy_heap;
    if (!lazy && g_vk.heap_probe && !getenv("LARECOMP_VK_NO_GMEM")) lazy = whole_import_probe_oom();
    if (lazy && (!g_vk.host_import || !g_vk.bda || !g_vk.ssbo_chunks)) {
        LOG("[vk] lazy heap import: not possible here (%s)\n", !g_vk.host_import ? "no host memory import" : !g_vk.bda ? "no buffer device addresses" : "no stores from fragment / vertex shaders");
        lazy = 0;
    }
    return lazy;
}

// Decided once (pthread_once): the render thread's draws, the translation and pipeline workers and the boot
// (backend_guest_heap_prepare) all ask, and a second caller must not see a half-made decision (shift is 0 until the
// fit loop below ends - a shader translated then would use one buffer while draws bind chunks).
static int gc_shift_decided = -1;
static void gmem_chunk_decide(void);
static pthread_once_t gc_decide_once = PTHREAD_ONCE_INIT;
static uint32_t gmem_chunk_shift(void) {
    pthread_once(&gc_decide_once, gmem_chunk_decide);
    return (uint32_t)gc_shift_decided;
}
static void gmem_chunk_decide(void) {
    int shift;
    const char *e = getenv("LARECOMP_VK_GMEM_CHUNK_MB");
    uint64_t lim = g_vk.props.limits.maxStorageBufferRange;
    gc_lazy = gmem_lazy();
    shift = 0;
    if (e) { uint64_t b = strtoull(e, NULL, 10) << 20; if (b) shift = 63 - __builtin_clzll(b); }
    else if (gc_lazy) shift = 24;
    else if (HEAP_MAX > lim && lim) shift = 63 - __builtin_clzll(lim);
    if (shift > 30) shift = 30;  // (1 GB at most: NVIDIA computes a block's length in signed 32 bits, a 2 GB range reads as negative)
    // The table holds GC_MAX chunks at most, and a stage's storage buffers (the windows, gfast, binding 17) its limit
    // (Intel: 200): a chunk size that doesn't fit grows until it does (4 MB asked for -> 16 MB). One buffer only where
    // one buffer is within maxStorageBufferRange.
    int asked = shift, n = 0;
    uint32_t per_stage = g_vk.props.limits.maxPerStageDescriptorStorageBuffers, per_set = g_vk.props.limits.maxDescriptorSetStorageBuffers;
    if (shift && gc_lazy && !g_vk.ssbo_chunks) {
        LOG("[vk] guest heap chunks: not possible here (no stores from fragment / vertex shaders): one buffer\n");
        shift = 0;
    }
    while (shift) {
        n = (int)((HEAP_MAX + (1ull << shift) - 1) >> shift);
        bool fits = n <= GC_MAX && (gc_lazy || ((uint32_t)n + 8 <= per_stage && (uint32_t)n + 1 <= per_set));
        if (fits) break;
        if ((1ull << shift) >= HEAP_MAX) { shift = 0; break; }  // (not even one chunk fits: one buffer)
        shift++;
    }
    if (shift != asked && asked)
        LOG("[vk] guest heap chunks of %llu MB don't fit here (%d chunks at most, %u storage buffers a stage, %u a set): %s\n",
            (unsigned long long)(1ull << asked) >> 20, GC_MAX, per_stage, per_set, shift ? "larger chunks" : "one buffer");
    if (!shift && HEAP_MAX > lim && lim) LOG("[vk] warning: one storage buffer over the heap exceeds this GPU's %llu MB range\n", (unsigned long long)lim >> 20);
    if (!shift) gc_lazy = false;
    gc_shift = (uint32_t)shift;
    gc_n = shift ? n : 0;
    maxwell_gmem_lazy = gc_lazy;
    maxwell_gmem_fs_miss = gc_lazy && getenv("LARECOMP_VK_GMEM_FS_MISS") && atoi(getenv("LARECOMP_VK_GMEM_FS_MISS")) != 0;
    if (maxwell_gmem_fs_miss) LOG("[vk] lazy chunks: every fragment shader counts misses, no early tests (LARECOMP_VK_GMEM_FS_MISS)\n");
    if (shift) LOG("[vk] guest heap bound to shaders in %llu MB %s (storage buffers up to %llu MB here)\n",
                   (unsigned long long)(1ull << shift) >> 20, gc_lazy ? "chunks, imported as the game binds them" : "windows", (unsigned long long)lim >> 20);
    gc_shift_decided = shift;
}

// The heap mapped so far, as the imports see it (SetHeapSize; pages beyond it don't exist yet).
static uint64_t gmem_heap_size(void) {
    uint64_t want = (kernel_heap_size() + 0xFFFF) & ~0xFFFFull;
    uint64_t ring = snap_ring_end();  // (overlap: the storage copies' ring right after the heap is the GPU's too)
    if (ring > want) want = ring;
    return want > HEAP_MAX ? HEAP_MAX : want;
}

static bool host_import(uint64_t off, uint64_t size, VkBuffer *buf, VkDeviceMemory *mem, bool bda);

// Lazy mode: chunk k imported (again, if the heap grew into it since). False: not mapped yet / the import failed.
static bool gc_import(int k) {
    uint64_t off = (uint64_t)k << gc_shift, heap = gmem_heap_size();
    if (k < 0 || k >= gc_n || off >= heap) return false;
    uint64_t size = heap - off < (1ull << gc_shift) ? heap - off : 1ull << gc_shift;
    if (gc[k].buf && gc[k].size >= size) return true;
    VkBuffer buf;
    VkDeviceMemory mem;
    if (!host_import(off, size, &buf, &mem, true)) {
        static int warned;
        if (warned++ < 8) LOG("[vk] guest heap chunk %d (%llu MB at +%llu MB): import failed\n", k, (unsigned long long)size >> 20, (unsigned long long)off >> 20);
        return false;
    }
    if (gc[k].buf) {  // (the heap grew into the chunk: the pending submission may still use the old import)
        vk_defer_buffer(gc[k].buf, gc[k].mem);
        gc_imported_bytes -= gc[k].size;
    } else {
        gc_imported++;
        // SwitchRecomp: an import stalls the render thread 70-100 ms in the driver (the bursts of slow frames in play on a
        // GTX 1070), so every chunk the game uses is remembered, and the next start imports them during its load.
        if (!getenv("SWR_LAS_NO_CHUNK_MEMORY")) gc_remember(k);
    }
    VkBufferDeviceAddressInfo ai = {.sType = VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO, .buffer = buf};
    gc[k].buf = buf; gc[k].mem = mem; gc[k].size = size;
    gc[k].addr = vkGetBufferDeviceAddress(g_vk.dev, &ai);
    gc_imported_bytes += size;
    gc_gen++;
    return true;
}

// SwitchRecomp: the boot's import of every chunk, on a background thread (host_import is device-level Vulkan only).
// The thread fills gc_bg[k] (state 1 = ready); the render thread adopts ready ones (gc_bg_adopt, at the set build) -
// gc[] is only written there. A chunk imported on demand meanwhile keeps its import: the staged one, never used, is
// freed. gc_bg_target: the heap size to cover (it grows while the game boots; the thread re-checks it).
static struct { _Atomic int state; VkBuffer buf; VkDeviceMemory mem; uint64_t size; } gc_bg[GC_MAX];
static _Atomic uint64_t gc_bg_target;
static _Atomic int gc_bg_running, gc_bg_pending;
static uint64_t gc_bg_t0;
static void *gc_bg_thread(void *arg) {
    (void)arg;
#ifdef _WIN32
    extern __declspec(dllimport) int __stdcall SetThreadPriority(void *, int);
    extern __declspec(dllimport) void *__stdcall GetCurrentThread(void);
    SetThreadPriority(GetCurrentThread(), -1);  // (THREAD_PRIORITY_BELOW_NORMAL: the game's own loading comes first)
#endif
    for (int pass = 0; pass < 2; pass++)       // remembered chunks first (the ones the start reaches), then the rest
        for (int k = 0; k < gc_n; k++) {
            if ((pass == 0) != (gc_remembered[k] != 0) || atomic_load(&gc_bg[k].state)) continue;
            uint64_t off = (uint64_t)k << gc_shift, heap = atomic_load(&gc_bg_target);
            if (off >= heap) continue;
            uint64_t size = heap - off < (1ull << gc_shift) ? heap - off : 1ull << gc_shift;
            if (gc[k].buf && gc[k].size >= size) { atomic_store(&gc_bg[k].state, 2); continue; }  // (a racy hint only)
            if (!host_import(off, size, &gc_bg[k].buf, &gc_bg[k].mem, true)) { atomic_store(&gc_bg[k].state, 2); continue; }
            gc_bg[k].size = size;
            atomic_fetch_add(&gc_bg_pending, 1);
            atomic_store(&gc_bg[k].state, 1);
        }
    atomic_store(&gc_bg_running, 0);
    return NULL;
}
static void gc_bg_start(uint64_t heap) {
    atomic_store(&gc_bg_target, heap);
    for (int k = 0; k < gc_n; k++) if (atomic_load(&gc_bg[k].state) == 2 && !gc[k].buf) atomic_store(&gc_bg[k].state, 0);  // (heap grew: retry)
    if (atomic_exchange(&gc_bg_running, 1)) return;
    if (!gc_bg_t0) gc_bg_t0 = SDL_GetTicksNS();
    pthread_t t;
    if (pthread_create(&t, NULL, gc_bg_thread, NULL) == 0) pthread_detach(t);
    else { atomic_store(&gc_bg_running, 0); for (int k = 0; k < gc_n; k++) if (!gc[k].buf) gc_import(k); }
}
static void gc_bg_adopt(void) {
    if (!atomic_load(&gc_bg_pending)) return;
    static int adopted;
    uint64_t heap = gmem_heap_size();
    for (int k = 0; k < gc_n; k++) {
        if (atomic_load(&gc_bg[k].state) != 1) continue;
        atomic_store(&gc_bg[k].state, 2);
        atomic_fetch_sub(&gc_bg_pending, 1);
        uint64_t off = (uint64_t)k << gc_shift;
        uint64_t need = off < heap ? (heap - off < (1ull << gc_shift) ? heap - off : 1ull << gc_shift) : 0;
        if ((gc[k].buf && gc[k].size >= gc_bg[k].size) || gc_bg[k].size < need) {  // (on demand got there first / heap outgrew it)
            vkDestroyBuffer(g_vk.dev, gc_bg[k].buf, NULL); vkFreeMemory(g_vk.dev, gc_bg[k].mem, NULL);
            if (gc_bg[k].size < need) atomic_store(&gc_bg[k].state, 0);
            continue;
        }
        if (gc[k].buf) { vk_defer_buffer(gc[k].buf, gc[k].mem); gc_imported_bytes -= gc[k].size; }
        else gc_imported++;
        VkBufferDeviceAddressInfo ai = {.sType = VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO, .buffer = gc_bg[k].buf};
        gc[k].buf = gc_bg[k].buf; gc[k].mem = gc_bg[k].mem; gc[k].size = gc_bg[k].size;
        gc[k].addr = vkGetBufferDeviceAddress(g_vk.dev, &ai);
        gc_imported_bytes += gc[k].size;
        gc_gen++;
        adopted++;
    }
    if (!atomic_load(&gc_bg_running) && !atomic_load(&gc_bg_pending))
        LOG("[vk] guest heap: %d chunks imported in the background, done %.0f ms after it started (%d in use now)\n",
            adopted, (SDL_GetTicksNS() - gc_bg_t0) / 1e6, gc_imported);
}

// SwitchRecomp: buffer textures that cross a chunk boundary (effects' light / particle lists). Each new address used to
// get its own import - 70-100 ms in the driver, the 200 ms stutters in fights. Now chunk pair k..k+1 is imported once
// (on demand the first time) and every such range in it is a view of that; the pairs used are remembered in
// cache/texel_pairs.txt and imported on a background thread at the next start, with the chunks.
static struct { _Atomic int state; VkBuffer buf; VkDeviceMemory mem; } gp[GC_MAX];  // 0 none, 1 importing, 2 ready, 3 failed
static uint8_t gp_remembered[GC_MAX];
static void gp_save(void) {
    mkdir("cache", 0755);
    FILE *f = fopen("cache/texel_pairs.txt.tmp", "w");
    if (!f) return;
    for (int k = 0; k < gc_n; k++) if (gp_remembered[k]) fprintf(f, "%llx\n", (unsigned long long)((uint64_t)k << gc_shift));
    fclose(f);
    remove("cache/texel_pairs.txt");
    rename("cache/texel_pairs.txt.tmp", "cache/texel_pairs.txt");
}
static void *gp_bg_thread(void *arg) {
    (void)arg;
#ifdef _WIN32
    extern __declspec(dllimport) int __stdcall SetThreadPriority(void *, int);
    extern __declspec(dllimport) void *__stdcall GetCurrentThread(void);
    SetThreadPriority(GetCurrentThread(), -1);
#endif
    uint64_t t0 = SDL_GetTicksNS(), heap = atomic_load(&gc_bg_target), cs = 1ull << gc_shift;
    int n = 0;
    for (int k = 0; k + 1 < gc_n; k++) {
        if (!gp_remembered[k] || ((uint64_t)(k + 2) << gc_shift) > heap) continue;
        int z = 0;
        if (!atomic_compare_exchange_strong(&gp[k].state, &z, 1)) continue;
        bool ok = host_import((uint64_t)k << gc_shift, 2 * cs, &gp[k].buf, &gp[k].mem, false);
        atomic_store(&gp[k].state, ok ? 2 : 3);
        n += ok;
    }
    LOG("[vk] buffer textures: %d chunk pairs imported in the background (%.0f ms)\n", n, (SDL_GetTicksNS() - t0) / 1e6);
    return NULL;
}
static void gp_bg_start(void) {
    static bool started;
    if (started || !gc_shift) return;
    started = true;
    FILE *f = fopen("cache/texel_pairs.txt", "r");
    if (!f) return;
    char line[64];
    int n = 0;
    while (fgets(line, sizeof line, f)) {
        int k = (int)(strtoull(line, NULL, 16) >> gc_shift);
        if (k >= 0 && k + 1 < gc_n && !gp_remembered[k]) { gp_remembered[k] = 1; n++; }
    }
    fclose(f);
    if (!n) return;
    pthread_t t;
    if (pthread_create(&t, NULL, gp_bg_thread, NULL) == 0) pthread_detach(t);
}
// The pair import for chunks k and k+1 (NULL: not possible yet, or the background thread has it right now)
static VkBuffer gp_get(int k) {
    if (k < 0 || k + 1 >= gc_n) return VK_NULL_HANDLE;
    int s = atomic_load(&gp[k].state);
    if (s == 2) return gp[k].buf;
    if (s != 0 || ((uint64_t)(k + 2) << gc_shift) > gmem_heap_size()) return VK_NULL_HANDLE;
    int z = 0;
    if (!atomic_compare_exchange_strong(&gp[k].state, &z, 1)) return VK_NULL_HANDLE;
    uint64_t t0 = SDL_GetTicksNS();
    bool ok = host_import((uint64_t)k << gc_shift, 2ull << gc_shift, &gp[k].buf, &gp[k].mem, false);
    atomic_store(&gp[k].state, ok ? 2 : 3);
    LOG("[vk] buffer textures: chunk pair %d imported (%s, %.1f ms; remembered for the next start)\n", k, ok ? "ok" : "failed", (SDL_GetTicksNS() - t0) / 1e6);
    if (ok && !gp_remembered[k]) { gp_remembered[k] = 1; gp_save(); }
    return ok ? gp[k].buf : VK_NULL_HANDLE;
}

// (snap_on, lazy chunks) The chunk holding the end of the game's heap may have been imported before the ring was
// decided, short of it: imported again over the ring (gc_import replaces it; the old import goes once its submissions
// are done). snap_state is set before this runs, so gmem_heap_size's answer includes the ring here.
static void snap_ring_import_tail(void) {
    if (!gc_lazy || !gc_shift) return;
    for (int k = (int)(snap_base >> gc_shift); k <= (int)((snap_base + SNAP_RING - 1) >> gc_shift) && k < gc_n; k++)
        if (gc[k].buf && gc[k].size < gmem_heap_size() - ((uint64_t)k << gc_shift)) gc_import(k);
}

// Pointers the game keeps in its uniform buffers (the lighting pass's light list, the grass's instance tables): the
// chunk a shader reaches that way has no storage buffer bound over it, so it is imported from the uniform buffer's
// contents - which the per-draw copy reads anyway - before the draw. Without this the first frame in such a chunk
// read 0 (chunk 47 at +752 MB at every scene entry, chunk 50 at the first grass cut: 576 misses over a tour). An
// 8-byte-aligned word pair that happens to look like a heap address imports a chunk for nothing: bounded, and logged.
#define GC_SCAN_MAX 48
static int gc_scan_warned;
static void gc_scan_pointers(const uint32_t *w, uint64_t bytes) {
    uint64_t heap = gmem_heap_size();
    prof_scan_calls++;
    prof_scan_bytes += bytes;
    for (uint64_t i = 0; i + 1 < bytes / 4; i += 2) {
        uint64_t v = (uint64_t)w[i] | (uint64_t)w[i + 1] << 32;
        if (v < HEAP_BASE || v - HEAP_BASE >= heap) continue;
        int k = (int)((v - HEAP_BASE) >> gc_shift);
        if (k >= gc_n || gc[k].buf) continue;
        if (gc_scanned >= GC_SCAN_MAX) {
            if (!gc_scan_warned++) LOG("[vk] guest heap: %d chunks imported for pointers in uniform buffers: no more\n", gc_scanned);
            return;
        }
        if (gc_import(k)) {
            gc_scanned++;
            gc_remember(k);
            LOG("[vk] guest heap chunk %d (+%llu MB): a pointer in a uniform buffer (%llx): imported\n", k,
                (unsigned long long)((uint64_t)k << gc_shift) >> 20, (unsigned long long)v);
        }
    }
}

// Whether a pointer scan can still import anything: some chunk of the heap mapped so far isn't imported (and the
// scan's import limit isn't used up). Once every chunk is in, the scans are skipped (guest_copy_ex).
static bool gc_scan_needed(void) {
    static uint64_t c_heap;
    static uint32_t c_gen;
    static int c_scanned = -1, c_warned;
    static bool c_need = true;
    uint64_t heap = gmem_heap_size();
    if (heap != c_heap || gc_gen != c_gen || gc_scanned != c_scanned || gc_scan_warned != c_warned) {
        c_heap = heap; c_gen = gc_gen; c_scanned = gc_scanned; c_warned = gc_scan_warned;
        c_need = false;
        if (gc_scanned < GC_SCAN_MAX || !gc_scan_warned) {
            int n = (int)((heap + (1ull << gc_shift) - 1) >> gc_shift);
            if (n > gc_n) n = gc_n;
            for (int k = 0; k < n && !c_need; k++) c_need = !gc[k].buf;
        }
    }
    return c_need;
}

// A heap range a draw or dispatch binds: its chunks get imported (lazy mode), and the chunk after it as well - the
// game's storage buffers are bound with sizes the shaders read past (the lighting pass's tile list: the misses sat
// 1-9 MB into the chunk after the bound range), and a size of 0 means "the rest of the buffer".
static void gc_touch(uint64_t off, uint64_t size) {
    if (!gc_lazy || off >= HEAP_MAX) return;
    int k0 = (int)(off >> gc_shift), k1 = (int)((off + (size ? size : 1) - 1) >> gc_shift) + 1;
    if (k1 >= gc_n) k1 = gc_n - 1;
    for (int k = k0; k <= k1; k++) if (!gc[k].buf) gc_import(k);
}

// The chunk set's layout: lazy mode the table (GChunks), GMiss and the draw's chunks (GDir<k>); windows one storage
// binding each (shader.h).
// (once: pipeline layouts are made on the build workers, sets on the render thread)
static pthread_once_t gc_layout_once = PTHREAD_ONCE_INIT;
static void gmem_chunk_layout_make(void);
static VkDescriptorSetLayout gmem_chunk_layout(void) {
    pthread_once(&gc_layout_once, gmem_chunk_layout_make);
    return gc_layout;
}
static void gmem_chunk_layout_make(void) {
    gmem_chunk_shift();  // (gc_lazy / gc_n decided)
    VkShaderStageFlags st_ = VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT | VK_SHADER_STAGE_COMPUTE_BIT;
    static VkDescriptorSetLayoutBinding lb[GC_MAX];
    uint32_t nb = 0;
    if (gc_lazy) {
        lb[nb++] = (VkDescriptorSetLayoutBinding){GMEM_CHUNK_BINDING, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1, st_, NULL};
        lb[nb++] = (VkDescriptorSetLayoutBinding){GMEM_MISS_BINDING, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, st_, NULL};
        for (int k = 0; k < GMEM_DIRECT_MAX; k++)
            lb[nb++] = (VkDescriptorSetLayoutBinding){GMEM_DIRECT_BINDING + k, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, st_, NULL};
    } else {
        for (int k = 0; k < gc_n; k++) lb[nb++] = (VkDescriptorSetLayoutBinding){GMEM_CHUNK_BINDING + k, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, st_, NULL};
    }
    VkDescriptorSetLayoutCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, .bindingCount = nb, .pBindings = lb};
    VK_CHECK(vkCreateDescriptorSetLayout(g_vk.dev, &ci, NULL, &gc_layout));
}

// The chunk set for the pending submission: the table of imported chunks, GMiss and the draw's chunks dk[k] (-1: none)
// as GDir<k> (lazy), or the windows. Lazy sets are kept per submission and chunk generation, keyed by dk: a frame has a
// handful of storage buffer chunk combinations, so a draw binds a set it already has (no allocation, no update).
// (gfast keep, see gres_prepare) large ranges held in gfast_buf across frames: lo..hi of the heap at gfast_buf + off,
// in step with the CPU's writes up to page generation gen. A read-only draw over one reads it there (GDir<k> with
// dk = GC_MAX + its index, gmem_direct_pick).
#define KEEP_MAX 4
// noback: its stores are no longer copied back to the heap (LARECOMP_VK_GFAST_KEEP_BACK=0, after `clean` refreshes in a
// row without a CPU write): the GPU copy is the only current one, and draws always read it.
// xlo..xhi: the bound bytes stores went to (what a drop copies back while noback; xhi 0: none)
typedef struct { uint64_t lo, hi, off, chk_seq, xlo, xhi; uint32_t gen, clean; bool on, synced, chk_ok, logged, noback; } KeepEnt;
static KeepEnt keep[KEEP_MAX];
static bool g_draw_stores;  // (the draw being bound stores to global memory: no kept copies)
static VkBuffer gfast_buf;
// May draws read kept range q's GPU copy: up to date, and the CPU hasn't written the range since (asked once a submission)
static bool keep_ok(int q) {
    KeepEnt *K = &keep[q];
    if (!K->on || !K->synced) return false;
    if (K->noback) return true;  // (the heap copy is behind: the GPU copy is the one to read)
    uint64_t seq = vk_pending_seq();
    if (K->chk_seq != seq) {
        uint32_t now;
        K->chk_seq = seq;
        K->chk_ok = pages_cpu_written(HEAP_BASE + K->lo, K->hi - K->lo, K->gen, &now) == 0;
    }
    if (K->chk_ok && !K->logged) {
        K->logged = true;
        LOG("[vk] gfast keep: draws read %llx+%llx from its GPU copy\n", (unsigned long long)(K->lo + HEAP_BASE), (unsigned long long)(K->hi - K->lo));
    }
    return K->chk_ok;
}
#define GC_SET_CACHE 32
static uint64_t gc_direct_bytes(int k) {  // (GDir<k>'s range: the chunk, within the storage buffer range limit)
    uint64_t lim = g_vk.props.limits.maxStorageBufferRange;
    return lim && gc[k].size > lim ? lim & ~3ull : gc[k].size;
}
static VkDescriptorSet gmem_chunk_set(const int dk[GMEM_DIRECT_MAX]) {
    if (!gc_dummy) {
        VkBufferCreateInfo bi = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = 4096,
                                 .usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT};
        VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO, .flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT};
        VmaAllocationInfo info;
        VK_CHECK(vmaCreateBuffer(g_vk.vma, &bi, &ai, &gc_dummy, &gc_dummy_mem, &info));
        memset(info.pMappedData, 0, 4096);
        bi.size = sizeof(uint32_t) * 2 * GC_MAX;  // n[GC_MAX] accesses, w[GC_MAX] lowest word index hit
        ai.flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT;
        ai.requiredFlags = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
        VK_CHECK(vmaCreateBuffer(g_vk.vma, &bi, &ai, &gc_miss_buf, &gc_miss_mem, &info));
        gc_miss = info.pMappedData;
        memset(gc_miss, 0, sizeof(uint32_t) * GC_MAX);
        memset(gc_miss + GC_MAX, 0xFF, sizeof(uint32_t) * GC_MAX);
    }
    uint64_t seq = vk_pending_seq();
    // A boot, or a reboot: the chunks shaders reached without a bind last time (this process, or cache/gmem_chunks.txt),
    // before they miss again. Once a boot per heap size (a chunk beyond the heap mapped so far comes when it grows) -
    // not "while nothing is imported": copies and storage buffers import chunks before the first set is built.
    gc_bg_adopt();
    if (gc_lazy && gc_remembered_heap != gmem_heap_size()) {
        gc_remembered_heap = gmem_heap_size();
        gc_remembered_load();
        // SwitchRecomp: every chunk of the game's heap, at the boot, where the system memory has room for all of it
        // (twice the heap): each chunk the game first touched in play stalled the render thread 70-100 ms in the driver,
        // and a new area touched several (0.3-0.8 s dead stops in fights). The imports run on a background thread
        // (gc_bg_thread) while the logos play - done here on the render thread they were a 7 s black screen at every
        // start (158 chunks on a GTX 1070); a chunk a draw needs before its turn is imported on demand as before.
        // Machines short of memory import on demand (the remembered chunks first). SWR_LAS_CHUNKS_ON_DEMAND=1: always.
        static int eager = -1;
        if (eager < 0) {
            eager = 0;
            if (!getenv("SWR_LAS_CHUNKS_ON_DEMAND")) {
                VkPhysicalDeviceMemoryProperties mp;
                vkGetPhysicalDeviceMemoryProperties(g_vk.phys, &mp);
                uint64_t sys = 0;
                for (uint32_t i = 0; i < mp.memoryHeapCount; i++)
                    if (!(mp.memoryHeaps[i].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT) && mp.memoryHeaps[i].size > sys) sys = mp.memoryHeaps[i].size;
                eager = sys >= 2 * gmem_heap_size() + (1ull << 30);
                LOG("[vk] guest heap: %s (heap %llu MB, system memory %llu MB)\n", eager ? "every chunk imported at the start" : "chunks imported on demand",
                    (unsigned long long)gmem_heap_size() >> 20, (unsigned long long)sys >> 20);
            }
        }
        if (eager) { gc_bg_start(gc_remembered_heap); gp_bg_start(); }
        else for (int k = 0; k < gc_n; k++) if (gc_remembered[k] && !gc[k].buf) gc_import(k);
    }
    static struct { VkDescriptorSet set; int dk[GMEM_DIRECT_MAX]; } cache[GC_SET_CACHE];
    static int ncache, next;
    static VkSpan tab_span;  // (the table for this submission and generation, shared by its sets)
    // (windows: also when the heap was imported again since - guest_direct / gfast_prepare re-import as it grows
    // mid-submission, and a set still on the old import read zeros past its end for the rest of the submission)
    static VkBuffer gc_set_heap;
    if (gc_set_seq != seq || gc_set_gen != gc_gen || (!gc_lazy && gc_set_heap != gmem_buf)) { ncache = 0; next = 0; gc_set = VK_NULL_HANDLE; }
    if (!gc_lazy) {
        if (gc_set) return gc_set;
    } else {
        for (int j = 0; j < ncache; j++)
            if (!memcmp(cache[j].dk, dk, sizeof cache[j].dk)) return cache[j].set;
    }
    static VkDescriptorBufferInfo bi[GC_MAX + 2 + GMEM_DIRECT_MAX];
    static VkWriteDescriptorSet w[GC_MAX + 2 + GMEM_DIRECT_MAX];
    VkDescriptorSet set = vk_alloc_set(gmem_chunk_layout());
    uint32_t nw = 0;
    if (gc_lazy) {  // GChunks: uvec4 per chunk = device address lo, hi, words (0: not imported), 0
        if (!ncache) {
            static uint32_t tab[GC_MAX * 4];
            for (int k = 0; k < gc_n; k++) {
                tab[k * 4 + 0] = (uint32_t)gc[k].addr; tab[k * 4 + 1] = (uint32_t)(gc[k].addr >> 32);
                tab[k * 4 + 2] = gc[k].buf ? (uint32_t)(gc[k].size >> 2) : 0; tab[k * 4 + 3] = 0;
            }
            tab_span = vk_transient_copy(tab, sizeof tab, 256);
        }
        bi[0] = (VkDescriptorBufferInfo){tab_span.buf, tab_span.off, sizeof(uint32_t) * GC_MAX * 4};
        bi[1] = (VkDescriptorBufferInfo){gc_miss_buf, 0, sizeof(uint32_t) * 2 * GC_MAX};
        w[nw++] = (VkWriteDescriptorSet){.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = set, .dstBinding = GMEM_CHUNK_BINDING,
                                         .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, .pBufferInfo = &bi[0]};
        w[nw++] = (VkWriteDescriptorSet){.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = set, .dstBinding = GMEM_MISS_BINDING,
                                         .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .pBufferInfo = &bi[1]};
        for (int j = 0; j < GMEM_DIRECT_MAX; j++) {  // (GDir<j>: the chunk's own import, whole; unused: the zero buffer)
            int k = dk[j];
            bi[2 + j] = k >= 0 && k < gc_n && gc[k].buf ? (VkDescriptorBufferInfo){gc[k].buf, 0, gc_direct_bytes(k)}
                                                       : (VkDescriptorBufferInfo){gc_dummy, 0, 4096};
            if (k >= GC_MAX && k < GC_MAX + KEEP_MAX && keep[k - GC_MAX].on && gfast_buf)  // (a kept range: its GPU copy)
                bi[2 + j] = (VkDescriptorBufferInfo){gfast_buf, keep[k - GC_MAX].off, keep[k - GC_MAX].hi - keep[k - GC_MAX].lo};
            w[nw++] = (VkWriteDescriptorSet){.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = set, .dstBinding = GMEM_DIRECT_BINDING + j,
                                             .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .pBufferInfo = &bi[2 + j]};
        }
        int slot = ncache < GC_SET_CACHE ? ncache++ : (next++ % GC_SET_CACHE);
        cache[slot].set = set;
        memcpy(cache[slot].dk, dk, sizeof cache[slot].dk);
    } else {  // windows of the one import; one past it is the dummy (reads 0, as the zero buffer before the import)
        VkDescriptorBufferInfo all = gmem_info();
        for (int k = 0; k < gc_n; k++) {
            uint64_t off = (uint64_t)k << gc_shift;
            if (all.buffer == gmem_buf && gmem_buf && off < gmem_size)
                bi[k] = (VkDescriptorBufferInfo){gmem_buf, off, gmem_size - off < (1ull << gc_shift) ? gmem_size - off : 1ull << gc_shift};
            else bi[k] = (VkDescriptorBufferInfo){gc_dummy, 0, 4096};
            w[nw++] = (VkWriteDescriptorSet){.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = set, .dstBinding = GMEM_CHUNK_BINDING + k,
                                             .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .pBufferInfo = &bi[k]};
        }
    }
    rec_UpdateDescriptorSets(nw, w);
    gc_set = set; gc_set_seq = seq; gc_set_gen = gc_gen; gc_set_heap = gmem_buf;
    return set;
}

// Lazy mode, a draw: the imported chunks under its vertex / fragment storage buffers, in slot order (shader.h
// GMEM_DIRECT_MAX): gd[] for the shaders' GDirect push constants (the range each GDir<k> covers), dk[] the chunks for
// the set's GDir<k> bindings. A range over two chunks gives both. Accesses there are storage buffer loads, not the table.
// LARECOMP_VK_GMEM_DIRECT=0: none (every access through the table, as before; no shader change).
static void gmem_direct_pick(uint32_t stages, uint32_t gd[GMEM_DIRECT_MAX * 4], int dk[GMEM_DIRECT_MAX]) {
    static int on = -1;
    if (on < 0) {
        on = !getenv("LARECOMP_VK_GMEM_DIRECT") || atoi(getenv("LARECOMP_VK_GMEM_DIRECT")) != 0;
        if (!on) LOG("[vk] lazy chunks: storage buffer chunks through the table too (LARECOMP_VK_GMEM_DIRECT=0)\n");
    }
    memset(gd, 0, sizeof(uint32_t) * GMEM_DIRECT_MAX * 4);
    for (int j = 0; j < GMEM_DIRECT_MAX; j++) dk[j] = -1;
    int n = 0;
    // A read-only draw's storage buffer inside a kept range reads the GPU copy (first: the entries are tried in order),
    // while the CPU hasn't written the range since it was last brought up to date (asked once a submission).
    for (int stage = 0; on && !g_draw_stores && stage < 2; stage++) {
        if (!(stages & (1u << stage))) continue;
        for (int i = 0; i < 16 && n < GMEM_DIRECT_MAX; i++) {
            uint64_t a = sbufs(stage)[i].addr, sz = sbufs(stage)[i].size;
            if (!sz || a < HEAP_BASE || a - HEAP_BASE >= HEAP_MAX) continue;
            uint64_t off = a - HEAP_BASE;
            for (int q = 0; q < KEEP_MAX; q++) {
                KeepEnt *K = &keep[q];
                if (!K->on || !K->synced || off < K->lo || off + sz > K->hi) continue;
                int j = 0;
                while (j < n && dk[j] != GC_MAX + q) j++;
                if (j < n || !keep_ok(q)) break;
                dk[n] = GC_MAX + q;
                gd[n * 4 + 0] = (uint32_t)(K->lo >> 2);
                gd[n * 4 + 1] = (uint32_t)((K->hi - K->lo) >> 2);
                n++;
                stat_gres[GRS_KEEP_DRAW]++;
                break;
            }
        }
    }
    for (int stage = 0; on && stage < 2; stage++) {
        if (!(stages & (1u << stage))) continue;
        for (int i = 0; i < 16 && n < GMEM_DIRECT_MAX; i++) {
            uint64_t a = sbufs(stage)[i].addr, sz = sbufs(stage)[i].size;  // (overlap: a snapshotted range's copy)
            if (a < HEAP_BASE || a - HEAP_BASE >= HEAP_MAX) continue;
            uint64_t off = a - HEAP_BASE;
            int k0 = (int)(off >> gc_shift), k1 = (int)((off + (sz ? sz : 1) - 1) >> gc_shift);
            for (int k = k0; k <= k1 && k < gc_n && n < GMEM_DIRECT_MAX; k++) {
                if (!gc[k].buf) continue;
                int j = 0;
                while (j < n && dk[j] != k) j++;
                if (j < n) continue;
                dk[n] = k;
                gd[n * 4 + 0] = (uint32_t)(((uint64_t)k << gc_shift) >> 2);
                gd[n * 4 + 1] = (uint32_t)(gc_direct_bytes(k) >> 2);
                gd[n * 4 + 2] = (uint32_t)gc[k].addr;
                gd[n * 4 + 3] = (uint32_t)(gc[k].addr >> 32);
                n++;
            }
        }
    }
}

// Binds the chunk set for a draw / dispatch whose shaders (stages: a mask of 1 << stage) use global memory: their storage
// buffers' chunks first.
static void gmem_chunk_bind(VkCommandBuffer cb, VkPipelineBindPoint bp, VkPipelineLayout layout, uint32_t set_index, uint32_t stages) {
    static int log_sb = -1;  // LARECOMP_LOG_GMEM_SBUF=1: each distinct storage buffer bound to a gmem shader, once
    if (log_sb < 0) log_sb = getenv("LARECOMP_LOG_GMEM_SBUF") != NULL;
    for (int stage = 0; stage < 6; stage++) {
        if (!(stages & (1u << stage))) continue;
        for (int i = 0; i < 16; i++) {
            uint64_t a = sbufs(stage)[i].addr, sz = sbufs(stage)[i].size;  // (overlap: a snapshotted range's copy - its chunk)
            if (a < HEAP_BASE || a - HEAP_BASE >= HEAP_MAX) continue;
            if (log_sb) {
                static uint64_t seen[64]; static int nseen;
                uint64_t key = a ^ (sz << 40) ^ ((uint64_t)(stage * 16 + i) << 56);
                int j = 0; while (j < nseen && seen[j] != key) j++;
                if (j == nseen && nseen < 64) { seen[nseen++] = key; LOG("[vk] gmem sbuf stage %d slot %d: %llx + %llx (chunk %d)\n", stage, i, (unsigned long long)a, (unsigned long long)sz, (int)((a - HEAP_BASE) >> gc_shift)); }
            }
            gc_touch(a - HEAP_BASE, sz);
        }
    }
    uint32_t gd[GMEM_DIRECT_MAX * 4];
    int dk[GMEM_DIRECT_MAX] = {-1, -1, -1, -1};
    bool direct = gc_lazy && bp == VK_PIPELINE_BIND_POINT_GRAPHICS;
    if (direct) gmem_direct_pick(stages, gd, dk);
    VkDescriptorSet set = gmem_chunk_set(dk);
    rec_CmdBindDescriptorSets(cb, bp, layout, set_index, 1, &set, 0, NULL);
    if (direct) rec_CmdPushConstants(cb, layout, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof gd, gd);
}

// Once a frame (the present's submission): a chunk shaders missed is imported for the next frame; the lowest address
// that missed is logged (a pointer the game keeps in a uniform buffer, which no bind told us about).
static void gc_frame(void) {
    if (!gc_shift || !gc_miss || !gc_lazy) return;
    for (int k = 0; k < gc_n; k++) {
        uint32_t m = gc_miss[k], w = gc_miss[GC_MAX + k];
        if (!m) continue;
        gc_miss[k] = 0;
        gc_miss[GC_MAX + k] = 0xFFFFFFFFu;
        stat_gc_misses += m;
        static int nlog;
        if (nlog++ < 40) LOG("[vk] guest heap chunk %d (+%llu MB): %u shader accesses before its import, lowest %llx: imported for the next frame\n", k,
                             (unsigned long long)((uint64_t)k << gc_shift) >> 20, m, (unsigned long long)HEAP_BASE + ((uint64_t)w << 2));
        gc_touch((uint64_t)k << gc_shift, 1);
        gc_remember(k);
    }
}

// In lazy mode the heap-side offsets are split at chunk boundaries. Batch consecutive,
// disjoint regions of the same chunk into one copy command. other is the GPU-side buffer.
static void gmem_copy(VkCommandBuffer cb, VkBuffer other, const VkBufferCopy *cp, int n, bool to_heap) {
    if (!gc_lazy) {
        if (to_heap) rec_CmdCopyBuffer(cb, other, gmem_buf, (uint32_t)n, cp);
        else rec_CmdCopyBuffer(cb, gmem_buf, other, (uint32_t)n, cp);
        return;
    }
    VkBuffer chunk = VK_NULL_HANDLE;
    VkBufferCopy batch[16];
    uint32_t count = 0;
    for (int i = 0; i < n; i++) {
        uint64_t h = to_heap ? cp[i].dstOffset : cp[i].srcOffset, o = to_heap ? cp[i].srcOffset : cp[i].dstOffset, left = cp[i].size;
        while (left) {
            int k = (int)(h >> gc_shift);
            uint64_t in = h - ((uint64_t)k << gc_shift), piece = (1ull << gc_shift) - in < left ? (1ull << gc_shift) - in : left;
            if (k < gc_n && (gc[k].buf || gc_import(k)) && in + piece <= gc[k].size) {
                VkBufferCopy c = to_heap ? (VkBufferCopy){o, in, piece} : (VkBufferCopy){in, o, piece};
                if (count) {
                    const VkBufferCopy *prev = &batch[count - 1];
                    if (chunk != gc[k].buf || count == sizeof batch / sizeof batch[0] ||
                        c.srcOffset < prev->srcOffset + prev->size || c.dstOffset < prev->dstOffset + prev->size) {
                        rec_CmdCopyBuffer(cb, to_heap ? other : chunk, to_heap ? chunk : other, count, batch);
                        count = 0;
                    }
                }
                chunk = gc[k].buf;
                batch[count++] = c;
            }
            h += piece; o += piece; left -= piece;
        }
    }
    if (count) rec_CmdCopyBuffer(cb, to_heap ? other : chunk, to_heap ? chunk : other, count, batch);
}

// The heap is there for the GPU over this range (one import, or lazy chunks: imported on demand).
static bool gmem_covers(uint64_t off, uint64_t size) {
    if (gc_lazy) {
        if (off + size > gmem_heap_size()) return false;
        gc_touch(off, size);
        for (int k = (int)(off >> gc_shift); k <= (int)((off + size - 1) >> gc_shift); k++) if (!gc[k].buf) return false;
        return true;
    }
    return gmem_buf && off + size <= gmem_size;
}


// Compute dispatches that use global memory: the imported heap is host memory across PCIe on a discrete GPU, and a
// shader storing to it in a loop crawls (the little chain chomps in Madam MeowMeow's house: ~8 ms a frame on a GTX 1660
// Super and on an RTX 3080 Ti alike, which the game then waits for on its fence - 49-53 fps there on the 1660). Before
// such a dispatch its bound storage buffers (sorted, merged) are copied into a device-local buffer, the address table
// (binding GMAP_BUFFER_INDEX) tells the shader (translate.c, GLSL compute) where each range sits, loads and stores
// inside them use that copy, and a shader that stores gets the ranges copied back to the heap right after it (the
// game alternates its buffer sets per frame: the CPU isn't writing them meanwhile). Accesses outside the table use
// the heap as before. LARECOMP_VK_GMEM_FAST=0: no copy (empty table: everything goes to the heap, the old behaviour).
#define GFAST_SIZE (32ull << 20)
static VkBuffer gfast_buf;
static VmaAllocation gfast_mem;
static uint32_t gmap_tab[(GMAP_MAX + 1) * 4];  // this dispatch's table (stage_set copies it into binding 20)
static VkBufferCopy gfast_cp[GMAP_MAX];       // its copies heap -> gfast_buf (reversed after a storing dispatch)
static int gfast_n;
static uint16_t gfast_slots[GMAP_MAX];        // the storage slots each table range holds
static VkBufferCopy gfast_back[GMAP_MAX];     // each range's exact bytes, gfast_buf -> heap (the copy back)
static uint32_t gfast_stamp;                  // this dispatch's stamp (gmap[GMAP_MAX].y: translate.c gfindw)

// The GPU's report of the table ranges each storing dispatch stored into (#355): the stamps gfindw leaves at
// GFAST_FLAG_WORD are copied after the dispatch into a host-visible ring, read once the submission is done
// (gfast_flags_poll) and noted per program and slot (csw_note: snap_storage's classes; gfast_finish's copy back).
#define GFR_N 8192  // (reports in flight: hundreds of dispatches a frame, up to three frames)
static VkBuffer gfr_buf;
static VmaAllocation gfr_mem;
static uint32_t *gfr_ptr;
static struct { uint64_t seq, code; uint32_t stamp; uint16_t slots[GMAP_MAX]; uint8_t n; bool busy; } gfr[GFR_N];
static int gfr_next, gfr_tail;  // (allocated in submission order: read from the tail while done)
static void gfast_flags_poll(void) {
    // A report cannot be ready until its submission reaches the driver.
    if (!gfr[gfr_tail].busy || gfr[gfr_tail].seq > rec_submitted()) return;
    uint64_t done = vk_completed_seq();
    while (gfr[gfr_tail].busy && gfr[gfr_tail].seq <= done) {
        int end = gfr_tail + 1;
        while (end < GFR_N && gfr[end].busy && gfr[end].seq <= done) end++;
        // Invalidate only the completed contiguous span. A ring wrap is a second span.
        const VkDeviceSize stride = GMAP_MAX * sizeof *gfr_ptr;
        vmaInvalidateAllocation(g_vk.vma, gfr_mem, gfr_tail * stride, (end - gfr_tail) * stride);
        for (int r = gfr_tail; r < end; r++) {
            uint16_t covered = 0, written = 0;
            for (int i = 0; i < gfr[r].n; i++) {
                covered |= gfr[r].slots[i];
                if (gfr_ptr[r * GMAP_MAX + i] == gfr[r].stamp) written |= gfr[r].slots[i];
            }
            csw_note(gfr[r].code, covered, written);
            gfr[r].busy = false;
        }
        gfr_tail = end % GFR_N;
    }
}

// (resident) dispatch k of a run binds gfast_buf at k * 256: its report words (GFAST_FLAG_WORD + i from there) are its
// own, so the reports of a whole run are copied out at its flush; the data sits at GRES_DATA0..GRES_TOP, below every
// dispatch's report words and above every bind offset.
#define GRES_K 512
#define GRES_DATA0 ((uint64_t)GRES_K * 256)
#define GRES_TOP ((uint64_t)GFAST_FLAG_WORD * 4)
static uint64_t gfast_bind;  // this dispatch's gfast descriptor offset (0 without residency)
static VkDescriptorBufferInfo gfast_info(void) {
    if (!gfast_buf) {
        VkBufferCreateInfo bi = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = GFAST_SIZE + GRES_DATA0,
                                 .usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT |
                                          VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_UNIFORM_TEXEL_BUFFER_BIT};
        VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE};
        VK_CHECK(vmaCreateBuffer(g_vk.vma, &bi, &ai, &gfast_buf, &gfast_mem, NULL));
    }
    return (VkDescriptorBufferInfo){gfast_buf, gfast_bind, GFAST_SIZE};
}

// ---- gmap_build (tools/test_vulkan_overlap.py extracts this block)
// The fast-copy table of a dispatch's storage slots: off[i] / size[i] the heap offset and size of slot i (size 0: not
// in the table). Each entry is one slot's range, 256-aligned for the loads (lo..hi) - overlapping ranges share one
// entry - with the slots it holds (bit i = storage slot i, the bit gfast_flags reports) and the exact bound bytes
// (xlo..xhi: what gets copied back, and where a store counts as the slot's - gmap[i].w, translate.c gfindw: the
// bytes before xlo in the low 8 bits, the words up to xhi above). Only overlaps merge: the report is per slot, and
// the copy back must not cover the memory between buffers, which the CPU may be writing meanwhile (one frame ahead
// with the overlap; gaps of up to 4 KB merged were copied back over its stores, #355). Fills tab[] (count / stamp
// left to the caller); returns the entries, -1 when they don't fit (GMAP_MAX, `room` bytes of gfast).
typedef struct { uint64_t lo, hi, xlo, xhi, off; uint16_t slots; } GmapEnt;
static int gmap_build(const uint64_t *off, const uint64_t *size, uint64_t top, uint64_t room, GmapEnt *r, uint32_t *tab, uint64_t *used) {
    int n = 0;
    for (int i = 0; i < 16; i++) {
        if (!size[i]) continue;
        uint64_t lo = off[i] & ~255ull, hi = (off[i] + size[i] + 255) & ~255ull, xhi = off[i] + size[i];
        if (hi > top) hi = top;
        if (xhi > top) xhi = top;
        int k = n++;
        while (k > 0 && r[k - 1].lo > lo) { r[k] = r[k - 1]; k--; }  // (insertion sort by start)
        r[k] = (GmapEnt){lo, hi, off[i], xhi, 0, (uint16_t)(1u << i)};
    }
    int m = 0;
    for (int i = 0; i < n; i++) {
        if (m && r[i].lo < r[m - 1].hi) {
            if (r[i].hi > r[m - 1].hi) r[m - 1].hi = r[i].hi;
            if (r[i].xlo < r[m - 1].xlo) r[m - 1].xlo = r[i].xlo;
            if (r[i].xhi > r[m - 1].xhi) r[m - 1].xhi = r[i].xhi;
            r[m - 1].slots |= r[i].slots;
        } else r[m++] = r[i];
    }
    if (m > GMAP_MAX) return -1;
    uint64_t o = 0;
    for (int i = 0; i < m; i++) {
        uint64_t len = r[i].hi - r[i].lo;
        if (o + len > room) return -1;
        r[i].off = o;
        tab[i * 4 + 0] = (uint32_t)r[i].lo;
        tab[i * 4 + 1] = (uint32_t)len;
        tab[i * 4 + 2] = (uint32_t)(o >> 2);
        tab[i * 4 + 3] = (uint32_t)(r[i].xlo - r[i].lo) | (uint32_t)((r[i].xhi - r[i].lo + 3) >> 2) << 8;
        o += (len + 255) & ~255ull;
    }
    *used = o;
    return m;
}
// ---- end gmap_build

static void gfast_barrier(VkCommandBuffer cb, VkPipelineStageFlags2 src_stage, VkAccessFlags2 src_access,
                          VkPipelineStageFlags2 dst_stage, VkAccessFlags2 dst_access) {
    VkMemoryBarrier2 barrier = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2,
        .srcStageMask = src_stage,
        .srcAccessMask = src_access,
        .dstStageMask = dst_stage,
        .dstAccessMask = dst_access,
    };
    VkDependencyInfo dependency = {
        .sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO,
        .memoryBarrierCount = 1,
        .pMemoryBarriers = &barrier,
    };
    rec_CmdPipelineBarrier2(cb, &dependency);
}

static void gfast_prepare(VkCommandBuffer cb, uint16_t storage_slots) {
    static int on = -1;
    if (on < 0) { const char *e = getenv("LARECOMP_VK_GMEM_FAST"); on = !e || atoi(e) != 0; }
    memset(gmap_tab, 0, sizeof gmap_tab);
    gfast_n = 0;
    gfast_bind = 0;
    if (!gc_lazy) gmem_info();  // (the heap import, made on first use)
    gfast_info();
    if (!on || (!gmem_buf && !gc_lazy)) return;
    gfast_flags_poll();
    uint64_t sa[16] = {0}, ss[16] = {0}, top = gc_lazy ? gmem_heap_size() : gmem_size;
    for (int i = 0; i < 16; i++) {  // heap offsets of the bound storage buffers (overlap: a snapshotted range's copy)
        if (!(storage_slots & (1u << i))) continue;
        uint64_t a = sbufs(5)[i].addr, sz = sbufs(5)[i].size;
        bool use = a && sz && a >= HEAP_BASE && gmem_covers(a - HEAP_BASE, sz);
        sa[i] = use ? a - HEAP_BASE : 0, ss[i] = use ? sz : 0;
    }
    GmapEnt r[16];
    uint64_t off = 0;
    int m = gmap_build(sa, ss, top, (uint64_t)GFAST_FLAG_WORD * 4, r, gmap_tab, &off);
    if (m < 0) { memset(gmap_tab, 0, sizeof gmap_tab); return; }  // (too much: the heap as before; the flags sit above)
    VkBufferCopy cp[16];
    for (int i = 0; i < m; i++) {
        cp[i] = (VkBufferCopy){r[i].lo, r[i].off, r[i].hi - r[i].lo};
        gfast_back[i] = (VkBufferCopy){r[i].off + (r[i].xlo - r[i].lo), r[i].xlo, r[i].xhi - r[i].xlo};
        gfast_slots[i] = r[i].slots;
    }
    if (!m) return;
    if (!++gfast_stamp) gfast_stamp = 1;
    gmap_tab[GMAP_MAX * 4 + 1] = gfast_stamp;
    if (getenv("LARECOMP_LOG_GFAST")) {  // (debug) =<shader code address hex>: that shader's first tables
        static int nlog;
        if (st.program->stages[5].code_addr == strtoull(getenv("LARECOMP_LOG_GFAST"), NULL, 16) && nlog++ < 40) {
            LOG("[gfast] cs %llx: %d ranges, %llu KB:", (unsigned long long)st.program->stages[5].code_addr, m, (unsigned long long)(off >> 10));
            for (int i = 0; i < m; i++) LOG(" %llx+%llx", (unsigned long long)(r[i].lo + HEAP_BASE), (unsigned long long)(r[i].hi - r[i].lo));
            LOG("\n");
        }
    }
    gmem_copy(cb, gfast_buf, cp, m, false);
    // The dispatch reads and may overwrite the ranges just copied into scratch.
    gfast_barrier(cb, VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT,
                  VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_READ_BIT | VK_ACCESS_2_SHADER_WRITE_BIT);
    gmap_tab[GMAP_MAX * 4] = (uint32_t)m;
    memcpy(gfast_cp, cp, (size_t)m * sizeof cp[0]);
    gfast_n = m;
}

// After a storing dispatch: its ranges back to the heap (before anything else reads them: draws, the CPU after the fence).
// The stamps go to the report ring first, then each range's bound bytes back to the heap.
static void gfast_finish(VkCommandBuffer cb, bool report_writes) {
    if (!gfast_n) return;
    // Copy-back and write reports consume the compute shader's scratch writes.
    gfast_barrier(cb, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_WRITE_BIT,
                  VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_READ_BIT | VK_ACCESS_2_TRANSFER_WRITE_BIT);
    uint64_t code = st.program->stages[5].code_addr;
    if (report_writes && !gfr_buf) {
        VkBufferCreateInfo bi = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = GFR_N * GMAP_MAX * 4, .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT};
        VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_HOST,
                                      .flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT};
        VmaAllocationInfo info;
        if (vmaCreateBuffer(g_vk.vma, &bi, &ai, &gfr_buf, &gfr_mem, &info) == VK_SUCCESS) gfr_ptr = info.pMappedData;
    }
    int rr = gfr_next;
    if (report_writes && gfr_ptr && code && !gfr[rr].busy) {  // (the ring full of pending reports: none from this dispatch)
        gfr_next = (gfr_next + 1) % GFR_N;
        VkBufferCopy fc = {(uint64_t)GFAST_FLAG_WORD * 4, (uint64_t)rr * GMAP_MAX * 4, (uint64_t)gfast_n * 4};
        rec_CmdCopyBuffer(cb, gfast_buf, gfr_buf, 1, &fc);
        gfr[rr].seq = vk_pending_seq(), gfr[rr].code = code, gfr[rr].stamp = gfast_stamp, gfr[rr].n = (uint8_t)gfast_n, gfr[rr].busy = true;
        memcpy(gfr[rr].slots, gfast_slots, sizeof gfast_slots);
    }
    gmem_copy(cb, gfast_buf, gfast_back, gfast_n, true);  // (every range: a slot written only now and then is never skipped)
    vk_full_barrier(cb);
    gfast_n = 0;
}

// ---- gfast resident (LARECOMP_VK_GFAST_RESIDENT=0: off, every dispatch copies in and back as above)
// The hundreds of tiny dispatches a combat frame makes (1-5 workgroups) each paid two copies across PCIe and three
// barriers: ~25 us apiece, ~10 ms of a heavy frame. Instead a run of consecutive gfast dispatches in one command buffer
// keeps its ranges in gfast_buf: a range already there (inside an entry) is used where it is, a new one gets its own
// space and is copied in once, and only compute -> compute barriers separate the dispatches. The run ends (gres_flush)
// at the first other command taken through vk_cmd - a draw or pass, a copy or transfer, a dispatch outside gfast, the
// submission's end - and on a partial overlap with an entry, a full scratch buffer, or a dispatch that uses the heap in
// place: the stored ranges' bound bytes go back to the heap once (the union of what each storing dispatch would have
// copied back; never the gaps between them), the run's write reports go to the gfr ring, then a full barrier.
#define GRES_MAXE 64   // entries (heap ranges held)
#define GRES_MAXD 256  // bound byte ranges to copy back
typedef struct { uint64_t lo, hi, off; bool pin; int kq; } GresEnt;  // kq: the kept range it is (-1: none)  // heap lo..hi at gfast_buf + off; pin: the dispatch being set up uses it
static GresEnt gres_e[GRES_MAXE];
static struct { uint64_t lo, hi; int e; } gres_d[GRES_MAXD];  // heap bytes lo..hi of entry e, stored into this run
static int gres_nd;
static VkBufferCopy gres_rep[GRES_K];  // the run's report copies (gfast_buf -> gfr_buf)
static int gres_nrep, gres_k;          // gres_k: the next dispatch's bind slot
static uint64_t gres_top = GRES_DATA0;
static int gfast_ent[GMAP_MAX];        // the entry each table range of this dispatch sits in
static bool gres_flushing;

static bool gres_on(void) {
    static int on = -1;
    if (on < 0) {
        const char *e = getenv("LARECOMP_VK_GFAST_RESIDENT");
        on = !e || atoi(e) != 0;
        LOG("[vk] gfast resident ranges %s\n", on ? "on" : "off (LARECOMP_VK_GFAST_RESIDENT=0)");
    }
    return on;
}

// why: 0 another command, 1 partial overlap, 2 full, 3 heap in place. The dispatch being set up (pinned entries) keeps
// its entries: a command its setup records (an image layout, a texture copy) ends the run around it.
static void gres_flush(VkCommandBuffer cb, int why) {
    if (gres_flushing || (!gres_ne && !gres_nrep)) return;
    gres_flushing = true;
    if (gres_nd || gres_nrep) {
        gfast_barrier(cb, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_WRITE_BIT,
                      VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_READ_BIT | VK_ACCESS_2_TRANSFER_WRITE_BIT);
        if (gres_nrep) rec_CmdCopyBuffer(cb, gfast_buf, gfr_buf, (uint32_t)gres_nrep, gres_rep);
        if (gres_nd) {
            static VkBufferCopy back[GRES_MAXD];
            int nb = 0;
            for (int i = 0; i < gres_nd; i++) {
                const GresEnt *e = &gres_e[gres_d[i].e];
                VkBufferCopy c = {e->off + (gres_d[i].lo - e->lo), gres_d[i].lo, gres_d[i].hi - gres_d[i].lo};
                if (e->kq >= 0 && keep[e->kq].on && keep[e->kq].noback) { stat_gres[GRS_KEEP_SKIP] += c.size; continue; }
                back[nb++] = c;
                stat_gres[GRS_BACK] += c.size;
            }
            if (nb) gmem_copy(cb, gfast_buf, back, nb, true);
        }
        vk_full_barrier(cb);
    }
    stat_gres[GRS_FL_CMD + why]++;
    int map[GRES_MAXE], n = 0;
    for (int i = 0; i < gres_ne; i++) {
        map[i] = -1;
        if (gres_e[i].pin) { map[i] = n; gres_e[n++] = gres_e[i]; }
    }
    for (int i = 0; i < gfast_n; i++) if (gfast_ent[i] >= 0) gfast_ent[i] = map[gfast_ent[i]];
    gres_ne = n;
    gres_nd = gres_nrep = 0;
    if (!n) gres_top = GRES_DATA0, gres_k = 0;  // (else the dispatch in setup keeps its space and bind slot until the next flush)
    gres_flushing = false;
}

// ---- gfast keep (LARECOMP_VK_GFAST_KEEP=0: off). A large range (the light clusters' 8 MB: 174b35500 writes it, the
// lighting pass reads it) was copied in from the heap across PCIe for every dispatch, back after it, and the draws then
// read it in place across PCIe again. Kept: it stays in gfast_buf (the top KEEP_SIZE, below the report words) from
// frame to frame; a run's first use copies in only the pages the CPU wrote since (the OS page write tracking, as the
// vertex cache), the copy back still keeps the heap current for everyone else, and read-only draws over it read the
// GPU copy (gmem_direct_pick). Dropped when another GPU writer stores there (vc_mark_gpu: a storing draw or a dispatch
// outside the run) or a dispatch binds it differently (a partial overlap); then it is an ordinary range again.
#define KEEP_SIZE (16ull << 20)
#define KEEP_BASE (GRES_TOP - KEEP_SIZE)
#define KEEP_MIN (1ull << 20)
static bool pt_init(void);
int vk_pages_written_runs(uint64_t addr, uint64_t size, uint32_t since, uint64_t (*runs)[2], int max_runs);
static void keep_drop(int q);
static bool keep_on(void) {
    static int on = -1;
    if (on < 0) {
        const char *e = getenv("LARECOMP_VK_GFAST_KEEP");
        on = (!e || atoi(e) != 0) && pt_init();
        LOG("[vk] gfast keep (large ranges held on the GPU across frames) %s\n", on ? "on" : e ? "off (LARECOMP_VK_GFAST_KEEP=0)" : "off (no page write tracking)");
    }
    return on;
}
static int keep_make(uint64_t lo, uint64_t hi) {
    uint64_t len = (hi - lo + 255) & ~255ull, at = KEEP_BASE;
    int q = 0;
    while (q < KEEP_MAX && keep[q].on) q++;
    if (q == KEEP_MAX || len > KEEP_SIZE) return -1;
    for (bool moved = true; moved;) {  // (first fit among the kept ranges' spaces)
        moved = false;
        for (int j = 0; j < KEEP_MAX; j++)
            if (keep[j].on && at < keep[j].off + ((keep[j].hi - keep[j].lo + 255) & ~255ull) && keep[j].off < at + len) {
                at = keep[j].off + ((keep[j].hi - keep[j].lo + 255) & ~255ull);
                moved = true;
            }
    }
    if (at + len > GRES_TOP) return -1;
    keep[q] = (KeepEnt){.lo = lo, .hi = hi, .off = at, .on = true};
    gc_gen++;  // (a chunk set from before may name this slot's earlier copy)
    stat_gres[GRS_KEEP_NEW]++;
    static int nlog;
    if (nlog++ < 8) LOG("[vk] gfast keep: %llx+%llx held on the GPU\n", (unsigned long long)(lo + HEAP_BASE), (unsigned long long)(hi - lo));
    return q;
}
// The copies that bring kept range K up to date with the heap (all of it the first time, or without page tracking).
static int keep_refresh(KeepEnt *K, VkBufferCopy *out, int max) {
    uint32_t now = 0;
    int w = pages_cpu_written(HEAP_BASE + K->lo, K->hi - K->lo, K->gen, &now), n = 0;
    bool full = !K->synced || w < 0;
    if (!full && w > 0) {
        uint64_t runs[32][2];
        int nr = vk_pages_written_runs(HEAP_BASE + K->lo, K->hi - K->lo, K->gen, runs, 32);
        if (nr < 0 || nr > 32 || nr > max) full = true;
        else for (int k = 0; k < nr; k++) out[n++] = (VkBufferCopy){K->lo + runs[k][0], K->off + runs[k][0], runs[k][1] - runs[k][0]};
    }
    if (full) out[0] = (VkBufferCopy){K->lo, K->off, K->hi - K->lo}, n = 1;
    for (int k = 0; k < n; k++) stat_gres[GRS_KEEP_IN] += out[k].size;
    // A range the CPU leaves alone for 120 runs in a row stops being copied back (the light lists: ~12 MB a frame across
    // PCIe; Kree Ship fight 2026-11-13: 58.7 FPS / 8.5 ms GPU, no warnings); the first CPU write seen brings the copy
    // back again (its pages just came in over the GPU's: logged). (The light flicker around Ghost Rider's head shows
    // with the copy back too: not this.) LARECOMP_VK_GFAST_KEEP_BACK=1: always copied back.
    static int back = -1;
    if (back < 0) { const char *e = getenv("LARECOMP_VK_GFAST_KEEP_BACK"); back = e && atoi(e) != 0; }
    if (K->synced && w > 0) {
        if (K->noback) {
            static int nlog;
            if (nlog++ < 8) LOG("[vk] gfast keep: CPU wrote %llx+%llx while not copied back: copied back again\n",
                                (unsigned long long)(K->lo + HEAP_BASE), (unsigned long long)(K->hi - K->lo));
            stat_gres[GRS_KEEP_WARN]++;
        }
        K->noback = false, K->clean = 0;
    } else if (!back && !K->noback && ++K->clean >= 120) {
        K->noback = true;
        static int nlog;
        if (nlog++ < 8) LOG("[vk] gfast keep: %llx+%llx no longer copied back to the heap\n",
                            (unsigned long long)(K->lo + HEAP_BASE), (unsigned long long)(K->hi - K->lo));
    }
    K->gen = now;
    K->synced = true;
    K->chk_seq = 0;
    return n;
}

static void gres_prepare(VkCommandBuffer cb, uint16_t storage_slots) {
    static int on = -1;
    if (on < 0) { const char *e = getenv("LARECOMP_VK_GMEM_FAST"); on = !e || atoi(e) != 0; }
    memset(gmap_tab, 0, sizeof gmap_tab);
    gfast_n = 0;
    gfast_bind = 0;
    for (int i = 0; i < gres_ne; i++) gres_e[i].pin = false;
    if (!gc_lazy) gmem_info();  // (the heap import, made on first use)
    gfast_info();
    if (!on || (!gmem_buf && !gc_lazy)) { gres_flush(cb, 3); return; }
    gfast_flags_poll();
    uint64_t sa[16] = {0}, ss[16] = {0}, top = gc_lazy ? gmem_heap_size() : gmem_size;
    for (int i = 0; i < 16; i++) {  // heap offsets of the bound storage buffers (overlap: a snapshotted range's copy)
        if (!(storage_slots & (1u << i))) continue;
        uint64_t a = sbufs(5)[i].addr, sz = sbufs(5)[i].size;
        bool use = a && sz && a >= HEAP_BASE && gmem_covers(a - HEAP_BASE, sz);
        sa[i] = use ? a - HEAP_BASE : 0, ss[i] = use ? sz : 0;
    }
    GmapEnt r[16];
    uint64_t used = 0;
    int m = gmap_build(sa, ss, top, GRES_TOP - GRES_DATA0, r, gmap_tab, &used);
    if (m <= 0) { memset(gmap_tab, 0, sizeof gmap_tab); gres_flush(cb, 3); return; }  // (the heap in place: up to date first)
    bool kon = keep_on();
    uint64_t dtop = kon ? KEEP_BASE : GRES_TOP, need = 0;  // (the run's own space ends below the kept ranges)
    int match[16], km[16];
    for (int pass = 0;; pass++) {
        bool partial = false;
        int nnew = 0;
        need = 0;
        for (int i = 0; i < m; i++) {
            match[i] = km[i] = -1;
            for (int j = 0; j < gres_ne; j++) {
                const GresEnt *e = &gres_e[j];
                if (r[i].lo >= e->hi || e->lo >= r[i].hi) continue;
                if (match[i] < 0 && e->lo <= r[i].lo && r[i].hi <= e->hi) match[i] = j;
                else partial = true;
            }
        }
        if (partial && !pass) { gres_flush(cb, 1); continue; }
        for (int i = 0; i < m; i++) {  // (a new range: inside a kept one, or large enough to be kept, or the run's space)
            if (match[i] >= 0) continue;
            nnew++;
            for (int q = 0; q < KEEP_MAX; q++) {
                KeepEnt *K = &keep[q];
                if (!K->on || r[i].lo >= K->hi || K->lo >= r[i].hi) continue;
                if (km[i] < 0 && K->lo <= r[i].lo && r[i].hi <= K->hi) km[i] = q;
                else {  // (bound differently now: the heap holds it - its last results first if they weren't copied back)
                    if (K->noback && K->xhi > K->xlo) {
                        VkBufferCopy c = {K->off + (K->xlo - K->lo), K->xlo, K->xhi - K->xlo};
                        gmem_copy(cb, gfast_buf, &c, 1, true);
                        vk_full_barrier(cb);
                        stat_gres[GRS_BACK] += c.size;
                    }
                    K->noback = false;
                    keep_drop(q);
                }
            }
            if (km[i] < 0 && kon && r[i].hi - r[i].lo >= KEEP_MIN) km[i] = keep_make(r[i].lo, r[i].hi);
            if (km[i] < 0) need += (r[i].hi - r[i].lo + 255) & ~255ull;
        }
        if (pass) break;
        if (gres_k >= GRES_K || gres_ne + nnew > GRES_MAXE || gres_top + need > dtop || gres_nd + m > GRES_MAXD) {
            gres_flush(cb, 2);
            continue;
        }
        break;
    }
    if (gres_top + need > dtop) { memset(gmap_tab, 0, sizeof gmap_tab); gres_flush(cb, 3); return; }  // (too much: the heap in place)
    static VkBufferCopy cp[16 + KEEP_MAX * 33];
    int nc = 0;
    gfast_bind = (uint64_t)gres_k * 256;
    gres_k++;
    for (int i = 0; i < m; i++) {
        uint64_t len = r[i].hi - r[i].lo;
        if (match[i] < 0 && km[i] >= 0)  // (two ranges of one kept range: the second finds the first's entry)
            for (int j = 0; j < gres_ne && match[i] < 0; j++)
                if (gres_e[j].lo <= r[i].lo && r[i].hi <= gres_e[j].hi) match[i] = j;
        if (match[i] < 0 && km[i] >= 0) {  // (a kept range's first use in this run: only what the CPU wrote since)
            KeepEnt *K = &keep[km[i]];
            match[i] = gres_ne++;
            gres_e[match[i]] = (GresEnt){K->lo, K->hi, K->off, false, km[i]};
            nc += keep_refresh(K, cp + nc, (int)(sizeof cp / sizeof cp[0]) - nc);
            stat_gres[GRS_KEEP_HIT]++;
        } else if (match[i] < 0) {
            match[i] = gres_ne++;
            gres_e[match[i]] = (GresEnt){r[i].lo, r[i].hi, gres_top, false, -1};
            cp[nc++] = (VkBufferCopy){r[i].lo, gres_top, len};
            gres_top += (len + 255) & ~255ull;
            stat_gres[GRS_NEW]++;
            stat_gres[GRS_IN] += len;
        } else stat_gres[GRS_REUSE]++;
        GresEnt *e = &gres_e[match[i]];
        e->pin = true;
        uint64_t at = e->off + (r[i].lo - e->lo);  // (256-aligned: entries and ranges start on 256)
        gfast_cp[i] = (VkBufferCopy){r[i].lo, at, len};
        gfast_back[i] = (VkBufferCopy){at + (r[i].xlo - r[i].lo), r[i].xlo, r[i].xhi - r[i].xlo};
        gfast_slots[i] = r[i].slots;
        gfast_ent[i] = match[i];
        gmap_tab[i * 4 + 2] = (uint32_t)((at - gfast_bind) >> 2);  // (words from this dispatch's bind offset)
    }
    if (!++gfast_stamp) gfast_stamp = 1;
    gmap_tab[GMAP_MAX * 4 + 1] = gfast_stamp;
    if (getenv("LARECOMP_LOG_GFAST")) {  // (debug) =<shader code address hex>: that shader's first tables
        static int nlog;
        if (st.program->stages[5].code_addr == strtoull(getenv("LARECOMP_LOG_GFAST"), NULL, 16) && nlog++ < 40) {
            LOG("[gfast] cs %llx: %d ranges (%d new), bind %llu KB:", (unsigned long long)st.program->stages[5].code_addr, m, nc,
                (unsigned long long)(gfast_bind >> 10));
            for (int i = 0; i < m; i++) LOG(" %llx+%llx", (unsigned long long)(r[i].lo + HEAP_BASE), (unsigned long long)(r[i].hi - r[i].lo));
            LOG("\n");
        }
    }
    if (nc) {
        gmem_copy(cb, gfast_buf, cp, nc, false);
        // The dispatch reads and may overwrite the ranges just copied into scratch.
        gfast_barrier(cb, VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT,
                      VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_READ_BIT | VK_ACCESS_2_SHADER_WRITE_BIT);
    }
    gmap_tab[GMAP_MAX * 4] = (uint32_t)m;
    gfast_n = m;
    stat_gres[GRS_DISP]++;
}

// After the dispatch: a storing one's report is queued for the flush (its own words at gfast_bind) and its ranges'
// bound bytes join what the flush copies back; its entries are released (a later flush may drop them).
static void gres_finish(bool stores, bool report_writes) {
    if (gfast_n && stores) {
        uint64_t code = st.program->stages[5].code_addr;
        if (report_writes && !gfr_buf) {
            VkBufferCreateInfo bi = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = GFR_N * GMAP_MAX * 4, .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT};
            VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_HOST,
                                          .flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT};
            VmaAllocationInfo info;
            if (vmaCreateBuffer(g_vk.vma, &bi, &ai, &gfr_buf, &gfr_mem, &info) == VK_SUCCESS) gfr_ptr = info.pMappedData;
        }
        int rr = gfr_next;
        if (report_writes && gfr_ptr && code && !gfr[rr].busy) {  // (the ring full of pending reports: none from this dispatch)
            gfr_next = (gfr_next + 1) % GFR_N;
            gres_rep[gres_nrep++] = (VkBufferCopy){gfast_bind + (uint64_t)GFAST_FLAG_WORD * 4, (uint64_t)rr * GMAP_MAX * 4, (uint64_t)gfast_n * 4};
            gfr[rr].seq = vk_pending_seq(), gfr[rr].code = code, gfr[rr].stamp = gfast_stamp, gfr[rr].n = (uint8_t)gfast_n, gfr[rr].busy = true;
            memcpy(gfr[rr].slots, gfast_slots, sizeof gfast_slots);
        }
        for (int i = 0; i < gfast_n; i++) {  // (every range, as gfast_finish; overlapping or touching ones of an entry merge)
            int e = gfast_ent[i];
            uint64_t lo = gfast_back[i].dstOffset, hi = lo + gfast_back[i].size;
            if (e < 0 || hi <= lo) continue;
            if (gres_e[e].kq >= 0) {  // (a kept range: where its stores went)
                KeepEnt *K = &keep[gres_e[e].kq];
                if (!K->xhi || lo < K->xlo) K->xlo = lo;
                if (hi > K->xhi) K->xhi = hi;
            }
            int j = 0;
            while (j < gres_nd && !(gres_d[j].e == e && lo <= gres_d[j].hi && gres_d[j].lo <= hi)) j++;
            if (j == gres_nd) { gres_d[gres_nd].lo = lo, gres_d[gres_nd].hi = hi, gres_d[gres_nd].e = e; gres_nd++; continue; }
            if (lo < gres_d[j].lo) gres_d[j].lo = lo;
            if (hi > gres_d[j].hi) gres_d[j].hi = hi;
            for (bool again = true; again;) {  // (the grown range may now meet others of the entry: one copy region each, never overlapping)
                again = false;
                for (int k = gres_nd - 1; k >= 0; k--) {
                    if (k == j || gres_d[k].e != e || gres_d[k].lo > gres_d[j].hi || gres_d[j].lo > gres_d[k].hi) continue;
                    if (gres_d[k].lo < gres_d[j].lo) gres_d[j].lo = gres_d[k].lo;
                    if (gres_d[k].hi > gres_d[j].hi) gres_d[j].hi = gres_d[k].hi;
                    gres_d[k] = gres_d[--gres_nd];
                    if (j == gres_nd) j = k;
                    again = true;
                }
            }
        }
    }
    for (int i = 0; i < gres_ne; i++) gres_e[i].pin = false;
    gfast_n = 0;
}

// ---- vertex / index cache
// Reading vertex / index data in place from the imported heap crosses PCIe for every vertex fetched on a discrete GPU
// (outdoors at 3x internal resolution on an RTX 3080 Ti: ~0.7-1.9 ms of GPU a frame; more on PCIe 3.0), and copying it
// per draw instead moves about as much onto the CPU. So each range bound for drawing gets a device-local copy, refreshed
// only where the CPU wrote since (the OS's page write tracking, plat_written_pages, asked at submission: vc_flush): one
// sequential GPU copy of the written pages in the submission's upload buffer (which completes before its draws) instead
// of fetches across the bus. Overlapping ranges are separate entries; the per-page generation keeps them all current.
// Pages the GPU writes itself (a compute dispatch's copy-back, gfast_finish) are never cached: draws over them read the
// heap in place as before, and so does everything when the OS gives no write tracking. LARECOMP_VK_VCACHE=0: off.
#define VC_PAGE 4096ull
#define VC_TAB 8192                   // entries (open addressing)
#define VC_MAX_RANGE (64ull << 20)    // larger bound ranges: read in place
#define VC_BUDGET (768ull << 20)      // device-local bytes kept; the least recently used go first
typedef struct { uint64_t lo, hi, used_seq; uint32_t gen, epoch; VkBuffer buf; VmaAllocation mem; bool gpu; } VcEnt;
static VcEnt vc_tab[VC_TAB];
static uint32_t vc_pend[VC_TAB];  // entries the pending submission draws from (vc_flush brings them up to date)
static int vc_npend;
static uint32_t *vc_page_gen;  // per heap page: the generation of its last CPU write seen (vc_gen when observed)
static uint8_t *vc_page_gpu;   // per heap page: written by the GPU
static uint32_t vc_gen = 1, vc_epoch = 1;  // (epoch: bumped when pages turn GPU-written: entries check again)
static uint64_t vc_bytes;
#define VC_DEAD 1024
static struct { VkBuffer b; VmaAllocation m; uint64_t seq; } vc_dead[VC_DEAD];
static int vc_ndead;
static int vc_on = -1;
// (profiler: draws served / read in place, bytes refreshed, write tracking queries, written pages seen, query time)
uint64_t prof_vc_hits, prof_vc_bypass, prof_vc_copied, prof_vc_queries, prof_vc_scan_pages, prof_vc_scan_ns;

static void vc_free_dead(bool all) {
    uint64_t done = vk_completed_seq();
    int k = 0;
    for (int i = 0; i < vc_ndead; i++) {
        if (!all && vc_dead[i].seq > done) { vc_dead[k++] = vc_dead[i]; continue; }
        vmaDestroyBuffer(g_vk.vma, vc_dead[i].b, vc_dead[i].m);
    }
    vc_ndead = k;
}

static bool vc_drop(VcEnt *e) {  // (freed once the submissions that may read it are done)
    if (vc_ndead == VC_DEAD) { vk_wait_seq(vk_pending_seq() - 1); vc_free_dead(false); }
    if (vc_ndead == VC_DEAD) return false;  // (all read by the pending submission: keep it)
    vc_dead[vc_ndead].b = e->buf; vc_dead[vc_ndead].m = e->mem; vc_dead[vc_ndead++].seq = e->used_seq;
    vc_bytes -= e->hi - e->lo;
    memset(e, 0, sizeof *e);
    return true;
}

// The page tables (vc_page_gen / vc_page_gpu) exist whenever the OS gives write tracking: the vertex cache and the
// texture upload checks (vk_pages_changed) share them. Each write tracking query resets the OS bits, so every query
// stamps the pages it saw written with a new generation, and each user compares against the generation it last saw.
static int pt_state = -1;  // 1: tracking, 0: none
static bool pt_init(void) {
    if (pt_state >= 0) return pt_state;
    uint64_t pg = VC_PAGE, one;
    int n = plat_written_pages(HEAP_BASE, VC_PAGE, &one, 1, &pg);  // (is there write tracking?)
    pt_state = n >= 0 && pg == VC_PAGE;
    if (!pt_state) { LOG("[vk] no page write tracking (%d, page %llu)\n", n, (unsigned long long)pg); return false; }
    vc_page_gen = calloc(HEAP_MAX / VC_PAGE, sizeof *vc_page_gen);
    vc_page_gpu = calloc(HEAP_MAX / VC_PAGE, 1);
    vc_page_gen[0] = ++vc_gen;  // (the probe took page 0's tracking)
    return true;
}

// Texture upload checks (textures.c): may guest memory [addr, addr + size) have changed since generation `since`?
// 0: no CPU write since, 1: written, -1: unknown (no tracking, outside the heap, or pages the GPU writes).
// *now: the generation to pass next time.
// (gpu_unknown: pages the GPU writes answer -1 - the upload checks; the storage write watch asks about the CPU alone)
static int pages_written(uint64_t addr, uint64_t size, uint32_t since, uint32_t *now, bool gpu_unknown) {
    if (!size || addr < HEAP_BASE || addr - HEAP_BASE + size > HEAP_MAX || !pt_init()) return -1;
    uint64_t lo = (addr - HEAP_BASE) & ~(VC_PAGE - 1), hi = (addr - HEAP_BASE + size + VC_PAGE - 1) & ~(VC_PAGE - 1);
    static uint64_t pages[4096];
    uint64_t pg = VC_PAGE;
    int n = plat_written_pages(HEAP_BASE + lo, hi - lo, pages, 4096, &pg);
    if (n < 0) return -1;
    uint32_t g = ++vc_gen;
    if (n >= 4096) for (uint64_t p = lo / VC_PAGE; p < hi / VC_PAGE; p++) vc_page_gen[p] = g;
    else for (int k = 0; k < n; k++) vc_page_gen[(pages[k] - HEAP_BASE) / VC_PAGE] = g;
    *now = g;
    int changed = 0;
    for (uint64_t p = lo / VC_PAGE; p < hi / VC_PAGE; p++) {
        if (gpu_unknown && vc_page_gpu[p]) return -1;
        if (vc_page_gen[p] > since) changed = 1;
    }
    return changed;
}
int vk_pages_changed(uint64_t addr, uint64_t size, uint32_t since, uint32_t *now) { return pages_written(addr, size, since, now, true); }
// After vk_pages_changed: the runs of pages of [addr, addr+size) written after `since`, as byte ranges from addr
// (at most max_runs; returns the run count, or max_runs + 1 when there are more). -1: no tracking.
int vk_pages_written_runs(uint64_t addr, uint64_t size, uint32_t since, uint64_t (*runs)[2], int max_runs) {
    if (!size || addr < HEAP_BASE || addr - HEAP_BASE + size > HEAP_MAX || !vc_page_gen) return -1;
    uint64_t base = addr - HEAP_BASE, lo = base / VC_PAGE, hi = (base + size + VC_PAGE - 1) / VC_PAGE;
    int n = 0;
    for (uint64_t p = lo; p < hi; p++) {
        if (vc_page_gen[p] <= since) continue;
        uint64_t e = p + 1;
        while (e < hi && vc_page_gen[e] > since) e++;
        if (n == max_runs) return max_runs + 1;
        uint64_t fb = p * VC_PAGE, eb = e * VC_PAGE;
        runs[n][0] = fb > base ? fb - base : 0;
        runs[n][1] = eb - base < size ? eb - base : size;
        n++;
        p = e - 1;
    }
    return n;
}
// After vk_pages_changed: how many pages of [addr, addr+size) were written after `since`, and the byte span (from addr)
// that covers them. -1: no tracking.
int vk_pages_written_span(uint64_t addr, uint64_t size, uint32_t since, uint64_t *first, uint64_t *end) {
    if (!size || addr < HEAP_BASE || addr - HEAP_BASE + size > HEAP_MAX || !vc_page_gen) return -1;
    uint64_t lo = (addr - HEAP_BASE) / VC_PAGE, hi = (addr - HEAP_BASE + size + VC_PAGE - 1) / VC_PAGE;
    int n = 0; uint64_t f = UINT64_MAX, e = 0;
    for (uint64_t p = lo; p < hi; p++)
        if (vc_page_gen[p] > since) { n++; if (p < f) f = p; e = p + 1; }
    if (!n) { *first = *end = 0; return 0; }
    uint64_t base = addr - HEAP_BASE, fb = f * VC_PAGE, eb = e * VC_PAGE;
    *first = fb > base ? fb - base : 0;
    *end = eb - base < size ? eb - base : size;
    return n;
}
// The storage write watch (watch_check): CPU writes only; the GPU's own writes to the range (DMA) don't count
static int pages_cpu_written(uint64_t addr, uint64_t size, uint32_t since, uint32_t *now) { return pages_written(addr, size, since, now, false); }
// Pages [addr, addr+size) stamped written after generation `since` by the looks so far (no OS query: the caller just
// looked at them). 1 yes, 0 no, -1 no tracking.
static int pages_seen_written(uint64_t addr, uint64_t size, uint32_t since) {
    if (!size || addr < HEAP_BASE || addr - HEAP_BASE + size > HEAP_MAX || !pt_init()) return -1;
    for (uint64_t p = (addr - HEAP_BASE) / VC_PAGE; p < (addr - HEAP_BASE + size + VC_PAGE - 1) / VC_PAGE; p++)
        if (vc_page_gen[p] > since) return 1;
    return 0;
}

// Heap pages [lo, hi) (offsets) written by the GPU: never cached from now on.
static bool keep_own;  // (a resident gfast dispatch's own stores: its kept ranges are where it wrote)
static void keep_drop(int q) {
    if (!keep[q].on) return;
    if (keep[q].noback) {  // (the heap never got this range's last GPU results: whoever reads it there sees older data)
        static int nlog;
        if (nlog++ < 8) LOG("[vk] gfast keep: %llx+%llx dropped while not copied back (another GPU writer)\n",
                            (unsigned long long)(keep[q].lo + HEAP_BASE), (unsigned long long)(keep[q].hi - keep[q].lo));
        stat_gres[GRS_KEEP_WARN]++;
    }
    keep[q].on = false;
    gc_gen++;  // (chunk sets naming its copy are made again)
    stat_gres[GRS_KEEP_DROP]++;
}
static void vc_mark_gpu(uint64_t lo, uint64_t hi) {
    if (!keep_own)  // another GPU writer to the heap there: a kept copy no longer matches it
        for (int q = 0; q < KEEP_MAX; q++) if (keep[q].on && lo < keep[q].hi && keep[q].lo < hi) keep_drop(q);
    if (!pt_init()) return;
    for (uint64_t p = lo / VC_PAGE; p < (hi + VC_PAGE - 1) / VC_PAGE && p < HEAP_MAX / VC_PAGE; p++) vc_page_gpu[p] = 1;
    vc_epoch++;
}

// A storing shader (stage 0 / 1 / 5) may write any of its bound storage buffers.
static void vc_mark_sbufs(int stage) {
    for (int i = 0; i < 16; i++) {
        uint64_t a = sbufs(stage)[i].addr, sz = sbufs(stage)[i].size;  // (overlap: the copy, where the shader wrote)
        if (a >= HEAP_BASE && sz && a - HEAP_BASE < HEAP_MAX) vc_mark_gpu(a - HEAP_BASE, a - HEAP_BASE + sz);
    }
}

static bool vcache_lookup(uint64_t addr, uint64_t size, VkBuffer *buf, VkDeviceSize *off) {
    if (vc_on < 0) {
        const char *e = getenv("LARECOMP_VK_VCACHE");
        vc_on = !e || atoi(e) != 0;
        // integrated GPU with a userptr heap (only with LARECOMP_WRITE_TRACKING=1: tracking is off there otherwise): the
        // heap already is the GPU's memory, no bus to save - the copies would only cost. LARECOMP_VK_VCACHE=1: on.
        if (vc_on && !e && gmem_userptr && g_vk.props.deviceType == VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU) {
            LOG("[vk] vertex cache off: integrated GPU\n");
            vc_on = 0;
        }
        if (vc_on && !pt_init()) {
            LOG("[vk] vertex cache off: no page write tracking\n");
            vc_on = 0;
        }
    }
    if (!vc_on || (!gmem_buf && !gc_lazy) || size > VC_MAX_RANGE) return false;
    uint64_t lo = (addr - HEAP_BASE) & ~(VC_PAGE - 1), hi = (addr - HEAP_BASE + size + VC_PAGE - 1) & ~(VC_PAGE - 1);
    if (!gmem_covers(lo, hi - lo)) return false;
    uint64_t pend = vk_pending_seq();
    uint64_t h = (lo * 0x9E3779B97F4A7C15ull) ^ (hi * 0xC2B2AE3D27D4EB4Full);
    uint32_t slot = (uint32_t)(h ^ (h >> 32)) & (VC_TAB - 1), free_slot = ~0u, old_slot = ~0u;
    VcEnt *e = NULL;
    for (int probe = 0; probe < 16; probe++, slot = (slot + 1) & (VC_TAB - 1)) {
        VcEnt *c = &vc_tab[slot];
        if (c->buf && c->lo == lo && c->hi == hi) { e = c; break; }
        if (!c->buf && free_slot == ~0u) free_slot = slot;
        if (c->buf && c->used_seq < pend && (old_slot == ~0u || c->used_seq < vc_tab[old_slot].used_seq)) old_slot = slot;
    }
    if (!e) {  // a new range: its own device-local buffer (gen 0: copied whole at the submission)
        if (vc_npend == VC_TAB) return false;
        if (vc_ndead) vc_free_dead(false);
        if (free_slot == ~0u) {
            if (old_slot == ~0u || !vc_drop(&vc_tab[old_slot])) return false;
            free_slot = old_slot;
        }
        while (vc_bytes + (hi - lo) > VC_BUDGET) {  // over budget: the least recently used entry goes
            int lru = -1;
            for (int i = 0; i < VC_TAB; i++)
                if (vc_tab[i].buf && vc_tab[i].used_seq < pend && (lru < 0 || vc_tab[i].used_seq < vc_tab[lru].used_seq)) lru = i;
            if (lru < 0 || !vc_drop(&vc_tab[lru])) return false;
        }
        e = &vc_tab[free_slot];
        VkBufferCreateInfo bi = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = hi - lo,
                                 .usage = VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT};
        VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE};
        if (vmaCreateBuffer(g_vk.vma, &bi, &ai, &e->buf, &e->mem, NULL) != VK_SUCCESS) { memset(e, 0, sizeof *e); return false; }
        e->lo = lo; e->hi = hi;
        vc_bytes += hi - lo;
    }
    if (e->epoch != vc_epoch) {  // (pages turned GPU-written since: is this range one of them?)
        e->gpu = false;
        for (uint64_t p = lo / VC_PAGE; p < hi / VC_PAGE && !e->gpu; p++) e->gpu = vc_page_gpu[p];
        e->epoch = vc_epoch;
    }
    if (e->gpu) { prof_vc_bypass++; return false; }
    if (e->used_seq != pend) {  // first use in this submission: brought up to date by vc_flush before it runs
        e->used_seq = pend;
        vc_pend[vc_npend++] = (uint32_t)(e - vc_tab);
    }
    prof_vc_hits++;
    *buf = e->buf;
    *off = addr - HEAP_BASE - lo;
    return true;
}

static int vc_pend_cmp(const void *a, const void *b) {
    uint64_t x = vc_tab[*(const uint32_t *)a].lo, y = vc_tab[*(const uint32_t *)b].lo;
    return x < y ? -1 : x > y;
}

// At submission (vk_submit_extra, before the upload buffer closes): the pages the CPU wrote in the ranges this
// submission draws from - one write tracking query per run of nearby ranges (a query costs about as much as scanning
// ~64 pages: ranges closer than that share one) - and their copies into the cache, ahead of the draws.
void vc_flush(void) {
    if (!vc_npend) return;
    qsort(vc_pend, (size_t)vc_npend, sizeof vc_pend[0], vc_pend_cmp);
    uint32_t g = ++vc_gen;
    static uint64_t pages[4096];
    uint64_t t0 = SDL_GetTicksNS();
    for (int i = 0; i < vc_npend;) {
        uint64_t lo = vc_tab[vc_pend[i]].lo, hi = vc_tab[vc_pend[i]].hi;
        int j = i + 1;
        for (; j < vc_npend && vc_tab[vc_pend[j]].lo <= hi + 64 * VC_PAGE; j++)
            if (vc_tab[vc_pend[j]].hi > hi) hi = vc_tab[vc_pend[j]].hi;
        uint64_t pg = VC_PAGE;
        int n = plat_written_pages(HEAP_BASE + lo, hi - lo, pages, 4096, &pg);
        prof_vc_queries++;
        if (n < 0 || n >= 4096) for (uint64_t p = lo / VC_PAGE; p < hi / VC_PAGE; p++) vc_page_gen[p] = g;  // (all)
        else for (int k = 0; k < n; k++) vc_page_gen[(pages[k] - HEAP_BASE) / VC_PAGE] = g;
        if (n > 0) prof_vc_scan_pages += (uint64_t)n;
        i = j;
    }
    prof_vc_scan_ns += SDL_GetTicksNS() - t0;
    VkCommandBuffer cb = vk_upload_cmd();
    for (int i = 0; i < vc_npend; i++) {
        VcEnt *e = &vc_tab[vc_pend[i]];
        VkBufferCopy cp[64];
        int nc = 0;
        for (uint64_t p = e->lo / VC_PAGE; p < e->hi / VC_PAGE; p++) {
            if (e->gen && vc_page_gen[p] <= e->gen) continue;
            uint64_t o = p * VC_PAGE;
            if (nc && cp[nc - 1].srcOffset + cp[nc - 1].size == o) { cp[nc - 1].size += VC_PAGE; continue; }
            if (nc == 64) { nc = 1; cp[0] = (VkBufferCopy){e->lo, 0, e->hi - e->lo}; break; }  // (scattered: the whole range)
            cp[nc++] = (VkBufferCopy){o, o - e->lo, VC_PAGE};
        }
        if (nc) {
            gmem_copy(cb, e->buf, cp, nc, false);
            for (int k = 0; k < nc; k++) prof_vc_copied += cp[k].size;
        }
        e->gen = g;
    }
    vc_npend = 0;
}

// Vertex / index data from the imported guest heap (renderer.m bind_guest reads g_guest_buffer the same way): the
// device-local cache above, else read in place - no per-draw copy, no index scan for the copy size. The game fences its
// CPU writes as on the Switch. Falls back to copies outside the heap or without the import; LARECOMP_VK_COPY_VERTICES=1
// forces copies.
static bool guest_direct(int kind, uint64_t addr, uint64_t size, VkBuffer *buf, VkDeviceSize *off) {  // kind: 0 vertex, 1 index (bind_note)
    static int copy = -1;
    if (copy < 0) copy = getenv("LARECOMP_VK_COPY_VERTICES") != NULL;
    if (copy || addr < HEAP_BASE) return false;
    bind_note(kind, addr, size);
    if (gc_lazy) {
        uint64_t o = addr - HEAP_BASE;
        if (!size || o + size > HEAP_MAX) return false;
        int k = (int)(o >> gc_shift);
        if ((int)((o + size - 1) >> gc_shift) != k || !gmem_covers(o, size)) return false;  // (crossing chunks: copied)
        if (vcache_lookup(addr, size, buf, off)) return true;
        *buf = gc[k].buf;
        *off = o - ((uint64_t)k << gc_shift);
        return true;
    }
    if (addr + size > HEAP_BASE + gmem_size && kernel_heap_size() != gmem_tried) { gmem_tried = kernel_heap_size(); gmem_info(); }
    if (!gmem_buf || addr + size > HEAP_BASE + gmem_size) return false;
    if (vcache_lookup(addr, size, buf, off)) return true;
    *buf = gmem_buf;
    *off = addr - HEAP_BASE;
    return true;
}

static int g_cs_n;  // (compute program table below)

// In-place reboot (device.c backend_reset; GPU idle): drop what is keyed by guest addresses - programs by code
// address (the old Prog / Pipe objects are leaked, so pipeline keys holding their pointers can't collide), compute
// programs, shared copies - and the heap import: its pages are replaced (re-imported on first use).
void vk_exec_reset(void) {
    memset(prog_tab, 0, sizeof prog_tab);
    memset(pipe_tab, 0, sizeof pipe_tab);
    bt_reset();  // (code addresses: the next boot's code may sit elsewhere)
    key_gen++;  // (the key memo: the tables' answers are gone)
    ds_gen++;   // (set reuse: the heap import below is destroyed at once)
    g_cs_n = 0;
    gcopy_gen++;
    if (gmem_buf) {
#ifdef __linux__
        bool placed = gmem_placed;
        heap_unmap_placed();
#endif
        vkDestroyBuffer(g_vk.dev, gmem_buf, NULL);
        vkFreeMemory(g_vk.dev, gmem_mem, NULL);
        gmem_buf = VK_NULL_HANDLE;
        gmem_mem = VK_NULL_HANDLE;
#ifdef __linux__
        if (placed && !plat_reset_guest(HEAP_BASE, HEAP_BASE + HEAP_MAX)) FATAL("cannot restore the guest heap mapping\n");
        gmem_dmabuf = false;  // (the next boot decides again)
#endif
    }
    gmem_size = gmem_tried = 0;
    for (int k = 0; k < gc_n; k++) {  // (lazy chunks: their pages are replaced too)
        if (gc[k].buf) { vkDestroyBuffer(g_vk.dev, gc[k].buf, NULL); vkFreeMemory(g_vk.dev, gc[k].mem, NULL); }
        memset(&gc[k], 0, sizeof gc[k]);
    }
    gc_imported = 0; gc_scanned = 0; gc_imported_bytes = 0; gc_gen++;  // (gc_remembered stays: the same heap layout next boot)
    gc_remembered_heap = 0;  // (imported again at the next boot's first chunk set)
    if (gc_miss) { memset(gc_miss, 0, sizeof(uint32_t) * GC_MAX); memset(gc_miss + GC_MAX, 0xFF, sizeof(uint32_t) * GC_MAX); }
    for (int i = 0; i < VC_TAB; i++)  // (the vertex cache: copies of the old pages)
        if (vc_tab[i].buf) vmaDestroyBuffer(g_vk.vma, vc_tab[i].buf, vc_tab[i].mem);
    memset(vc_tab, 0, sizeof vc_tab);
    vc_npend = 0;
    vc_free_dead(true);
    vc_bytes = 0;
    if (vc_page_gpu) memset(vc_page_gpu, 0, HEAP_MAX / VC_PAGE);
    vc_epoch++;
    snap_reset();  // (overlap: the storage copies' ring follows the heap, decided again once it is set up)
    st_defaults();
}

// Shadow (sampler*Shadow) slots need a depth view whose format can be compared (VUID-vkCmdDrawIndexed-None-06479):
// the colour dummy or a colour texture there is replaced by a 1x1 depth dummy at 1.0 (lit, textures.c). Each cause is
// logged once (LARECOMP_SHADOW_SLOT_LOG=1: every change of cause / handle, up to 200 lines), with the texture's
// address, size and format, so a run shows why the slot had nothing usable.
static void shadow_slot_check(int stage, const ShaderTexture *st_, int i, uint64_t h, uint32_t tic, const NvnTexEntry *e,
                              NvnTexture *t, VkImageView *view) {
    VkImageView dummy = vk_dummy_view(st_->type);
    if (*view && *view != dummy && t && vk_tex_depth_compare(t)) return;
    enum { HANDLE0, NO_ENTRY, FINALIZED, UNREGISTERED, MULTISAMPLE, FEEDBACK_ARRAY, VIEW_FAILED, TYPE_MISMATCH,
           DEPTH_NO_COMPARE, COLOUR, NCAUSE };
    static const char *names[NCAUSE] = {"handle 0 (nothing bound)", "handle past the texture pool", "texture finalized",
                                        "pool slot not registered", "multisample texture", "feedback snapshot as array",
                                        "view creation failed", "type mismatch", "depth format without compare support",
                                        "colour format"};
    TexBackend *b = t ? (TexBackend *)t->backend : NULL;
    int why;
    if (!h) why = HANDLE0;
    else if (!e) why = NO_ENTRY;
    else if (!t) why = e->dead_format ? FINALIZED : UNREGISTERED;
    else if (*view == dummy || !*view) {
        bool fb = false;
        for (int k = 0; k < nfeedback; k++) fb |= feedback_tex[k] == e->tex;
        why = b && b->samples > 1 ? MULTISAMPLE : fb && st_->type == TEXTYPE_2D_ARRAY ? FEEDBACK_ARRAY : !*view ? VIEW_FAILED : TYPE_MISMATCH;
    } else why = b && (b->aspect & VK_IMAGE_ASPECT_DEPTH_BIT) ? DEPTH_NO_COMPARE : COLOUR;
    static int verbose = -1, nverbose;
    static bool logged[NCAUSE];
    static int last_why = -1;
    static uint64_t last_h;
    if (verbose < 0) verbose = getenv("LARECOMP_SHADOW_SLOT_LOG") != NULL;
    bool log = !logged[why] || (verbose && nverbose < 200 && (why != last_why || h != last_h));
    if (log) {
        logged[why] = true;
        if (verbose) nverbose++;
        last_why = why; last_h = h;
        if (t)
            LOG("[vk] shadow slot t%d (stage %d, type %d) f%llu fs %016llx: %s - handle %#llx tic %u, texture %#llx %ux%ux%u "
                "target %u nvn fmt %#x vk fmt %d aspect %#x samples %u: 1x1 depth dummy instead%s\n",
                i, stage, st_->type, (unsigned long long)vk_frame_counter(), (unsigned long long)g_cur_fs_hash, names[why],
                (unsigned long long)h, tic, (unsigned long long)t->addr, t->width, t->height, t->depth, t->target, t->format,
                b ? b->format : 0, b ? b->aspect : 0, b ? b->samples : 0, verbose ? "" : " (once per cause)");
        else
            LOG("[vk] shadow slot t%d (stage %d, type %d) f%llu fs %016llx: %s - handle %#llx tic %u (finalized nvn fmt %#x): "
                "1x1 depth dummy instead%s\n", i, stage, st_->type, (unsigned long long)vk_frame_counter(),
                (unsigned long long)g_cur_fs_hash, names[why], (unsigned long long)h, tic, e && e->dead_format ? e->dead_format - 1 : 0,
                verbose ? "" : " (once per cause)");
    }
    *view = vk_dummy_depth_view(st_->type);
}

// SwitchRecomp: buffer textures as texel buffers over the guest's own memory, so what the game writes is what shaders
// read (MUA3's light and instance tables, millions of texels: no image can hold them).
static VkBufferView texel_view_make(VkBuffer buf, uint64_t off, uint64_t bytes, VkFormat f) {
    VkBufferViewCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_BUFFER_VIEW_CREATE_INFO, .buffer = buf, .format = f, .offset = off, .range = bytes};
    VkBufferView v = VK_NULL_HANDLE;
    return vkCreateBufferView(g_vk.dev, &ci, NULL, &v) == VK_SUCCESS ? v : VK_NULL_HANDLE;
}
static VkBufferView texel_dummy(int kind) {
    static VkBufferView views[3];VkBufferView v=views[kind];
    if (v) return v;
    VkBufferCreateInfo bi = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = 65536, .usage = VK_BUFFER_USAGE_UNIFORM_TEXEL_BUFFER_BIT, .sharingMode = VK_SHARING_MODE_EXCLUSIVE};
    VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO, .flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT};
    VmaAllocationInfo inf; VkBuffer b; VmaAllocation m;
    if (vmaCreateBuffer(g_vk.vma, &bi, &ai, &b, &m, &inf) != VK_SUCCESS) FATAL("[vk] texel buffer dummy failed\n");
    memset(inf.pMappedData, 0, 65536);
    return views[kind] = texel_view_make(b, 0, 65536, kind==2?VK_FORMAT_R32G32B32A32_UINT:kind==1?VK_FORMAT_R32G32B32A32_SINT:VK_FORMAT_R32G32B32A32_SFLOAT);
}
static VkBufferView texel_view_of(NvnTexture *t,uint32_t format) {
    extern VkFormat vk_texel_format(uint32_t);
    static struct { uint64_t addr, bytes; uint32_t fmt; VkBufferView view; } tab[1024];
    static int warned;
    if (getenv("SWR_LAS_NO_TEXEL")) return VK_NULL_HANDLE;
    uint64_t bpb = t->layout.fmt && t->layout.fmt->bpb ? t->layout.fmt->bpb : 4, bytes = (uint64_t)t->width * bpb;
    if (!t->addr || !bytes || t->addr < HEAP_BASE) return VK_NULL_HANDLE;
    uint32_t j = (uint32_t)((t->addr >> 4) ^ (bytes >> 2) ^ ((uint64_t)format << 7)) & 1023;
    for (int k = 0; k < 1024; k++, j = (j + 1) & 1023) {
        if (tab[j].addr == t->addr && tab[j].bytes == bytes && tab[j].fmt == format) return tab[j].view;
        if (!tab[j].addr) break;
    }
    VkFormat f = vk_texel_format(format);
    uint64_t off = t->addr - HEAP_BASE, base = off & ~0xFFFull, size = (off + bytes - base + 0xFFF) & ~0xFFFull;
    uint64_t in = off - base, al = g_vk.props.limits.minTexelBufferOffsetAlignment;
    VkBuffer b; VkDeviceMemory m;
    VkBufferView v = VK_NULL_HANDLE;
    if (al && (in % al) && warned++ < 8) LOG("[vk] buffer texture %llx: offset not aligned for a texel buffer\n", (unsigned long long)t->addr);
    // SwitchRecomp: a view over the chunk already imported. A separate import per address stalled the render thread 70-100 ms
    // each in the driver, so a burst of effects (new addresses every frame) meant a burst of slow frames, and pinned memory
    // for good. Only a range over two chunks, or in a chunk the heap may still grow into, is imported on its own.
    if (gc_lazy && gc_shift && !getenv("SWR_LAS_TEXEL_IMPORT")) {
        int k = (int)(off >> gc_shift);
        uint64_t cin = off - ((uint64_t)k << gc_shift), cs = 1ull << gc_shift;
        if (k < gc_n && cin + bytes <= cs && (gc[k].buf || gc_import(k)) && gc[k].size == cs)
            v = texel_view_make(gc[k].buf, cin - (al ? cin % al : 0), bytes + (al ? cin % al : 0), f);
        else if (k + 1 < gc_n && cin + bytes > cs && cin + bytes <= 2 * cs) {  // (across two chunks: the pair's import)
            VkBuffer pb = gp_get(k);
            if (pb) v = texel_view_make(pb, cin - (al ? cin % al : 0), bytes + (al ? cin % al : 0), f);
        }
    }
    uint64_t fb0 = SDL_GetTicksNS();
    bool fell = !v;
    if (!v && host_import(base, size, &b, &m, false)) v = texel_view_make(b, in - (al ? in % al : 0), bytes, f);
    if (fell) {   // (what is still left to the slow per-address import)
        static int nfb;
        if (nfb < 40 && gc_shift) { nfb++; int k = (int)(off >> gc_shift);
            LOG("[vk] buffer texture %llx+%llu: own import %.1f ms (chunk %d at +%llu, chunk size %llu)\n", (unsigned long long)t->addr,
                (unsigned long long)bytes, (SDL_GetTicksNS() - fb0) / 1e6, k, (unsigned long long)(off - ((uint64_t)k << gc_shift)),
                (unsigned long long)(k < gc_n ? gc[k].size : 0)); }
    }
    if (!v && warned++ < 8) LOG("[vk] buffer texture %llx (%llu bytes, nvn fmt %#x): no view\n", (unsigned long long)t->addr, (unsigned long long)bytes, format);
    tab[j].addr = t->addr; tab[j].bytes = bytes; tab[j].fmt = format; tab[j].view = v;
    return v;
}
// A buffer texture inside a kept range (the light lists the lighting pass and the lit materials read): a view of the
// GPU copy instead of the heap across PCIe, while the copy is current (keep_ok). Views of gfast_buf live as long as it.
static VkBufferView keep_texel_view(NvnTexture *t, uint32_t format) {
    extern VkFormat vk_texel_format(uint32_t);
    uint64_t bpb = t->layout.fmt && t->layout.fmt->bpb ? t->layout.fmt->bpb : 4, bytes = (uint64_t)t->width * bpb;
    if (!t->addr || !bytes || t->addr < HEAP_BASE || !gfast_buf) return VK_NULL_HANDLE;
    uint64_t off = t->addr - HEAP_BASE, al = g_vk.props.limits.minTexelBufferOffsetAlignment;
    int q = 0;
    while (q < KEEP_MAX && !(keep[q].on && off >= keep[q].lo && off + bytes <= keep[q].hi)) q++;
    if (q == KEEP_MAX || !keep_ok(q)) return VK_NULL_HANDLE;
    uint64_t at = keep[q].off + (off - keep[q].lo);
    if (al && at % al) return VK_NULL_HANDLE;
    stat_gres[GRS_KEEP_DRAW]++;
    static struct { uint64_t at, bytes; uint32_t fmt; VkBufferView view; } tab[64];
    static int ntab, next;
    for (int k = 0; k < ntab; k++) if (tab[k].at == at && tab[k].bytes == bytes && tab[k].fmt == format) return tab[k].view;
    VkBufferView v = texel_view_make(gfast_buf, at, bytes, vk_texel_format(format));
    if (!v) return VK_NULL_HANDLE;
    int k = ntab < 64 ? ntab++ : next++ % 64;  // (a replaced view may still be in flight: kept, not destroyed - 64 is plenty)
    if (tab[k].view) { static int nleak; if (nleak++ < 4) LOG("[vk] gfast keep: texel view table full\n"); }
    tab[k].at = at, tab[k].bytes = bytes, tab[k].fmt = format, tab[k].view = v;
    return v;
}
static VkBufferView texel_view_for(int stage, ShaderInfo *si, int i) {
    ShaderTexture *st_ = &si->tex[i];
    int slot = ((int)st_->handle_offset - 0x20) / 8;
    uint64_t h = (slot >= 0 && slot < 32) ? st.tex[stage][slot] : (slot >= 32 && slot < 40) ? st.img[stage][slot - 32] : 0;
    uint32_t tic = h & 0xFFFFF;
    VkBufferView v = VK_NULL_HANDLE;
    if (h && st.tpool && tic < (uint32_t)st.tpool->count) {
        NvnTexture *t = ((NvnTexEntry *)st.tpool->entries)[tic].tex;
        if (t && t->target==10) {NvnTexEntry* e=&((NvnTexEntry*)st.tpool->entries)[tic];uint32_t fmt=e->has_view && (e->view.setmask&4)?e->view.format:t->format;
            v = keep_texel_view(t, fmt);
            if (!v) v = texel_view_of(t,fmt);}
    }
    return v ? v : texel_dummy(st_->numeric_kind);
}

// (debug) LARECOMP_LOG_GFAST_KEEP=1: how draws reach the kept ranges - a storage slot, a constant buffer or a buffer
// texture over one, with the fragment shader's hash and whether the draw stores (each combination once, 60 lines).
static void keep_log_draw(ShaderInfo *vi, ShaderInfo *fi, bool stores) {
    static int on = -1, nlog;
    if (on < 0) on = getenv("LARECOMP_LOG_GFAST_KEEP") != NULL;
    if (!on || nlog >= 60) return;
    static uint64_t seen[256];
    static int nseen;
    for (int stage = 0; stage < 2; stage++) {
        ShaderInfo *si = stage ? fi : vi;
        for (int kind = 0; kind < 3; kind++)
            for (int i = 0; i < (kind == 2 ? (si ? si->ntex : 0) : 16); i++) {
                uint64_t a = 0, sz = 0;
                if (kind == 0) a = st.sbuf[stage][i].addr, sz = st.sbuf[stage][i].size;
                else if (kind == 1) a = st.ubuf[stage][i].addr, sz = st.ubuf[stage][i].size;
                else if (si->tex[i].type == TEXTYPE_BUFFER) {
                    int slot = ((int)si->tex[i].handle_offset - 0x20) / 8;
                    uint64_t h = (slot >= 0 && slot < 32) ? st.tex[stage][slot] : (slot >= 32 && slot < 40) ? st.img[stage][slot - 32] : 0;
                    uint32_t tic = h & 0xFFFFF;
                    NvnTexture *t = h && st.tpool && tic < (uint32_t)st.tpool->count ? ((NvnTexEntry *)st.tpool->entries)[tic].tex : NULL;
                    if (t && t->target == 10) a = t->addr, sz = (uint64_t)t->width * (t->layout.fmt && t->layout.fmt->bpb ? t->layout.fmt->bpb : 4);
                }
                if (!sz || a < HEAP_BASE) continue;
                for (int q = 0; q < KEEP_MAX; q++) {
                    if (!keep[q].on || a - HEAP_BASE >= keep[q].hi || keep[q].lo >= a - HEAP_BASE + sz) continue;
                    uint64_t key = g_cur_fs_hash ^ ((uint64_t)(stage * 64 + kind * 16 + (i & 15)) << 52) ^ ((uint64_t)q << 48);
                    int j = 0;
                    while (j < nseen && seen[j] != key) j++;
                    if (j < nseen) continue;
                    if (nseen < 256) seen[nseen++] = key;
                    LOG("[keep] draw fs %016llx %s %s %d: %llx+%llx (kept %llx+%llx)%s%s\n", (unsigned long long)g_cur_fs_hash,
                        stage ? "fs" : "vs", kind == 0 ? "storage" : kind == 1 ? "cbuf" : "buffer texture", i,
                        (unsigned long long)a, (unsigned long long)sz, (unsigned long long)(keep[q].lo + HEAP_BASE),
                        (unsigned long long)(keep[q].hi - keep[q].lo), stores ? ", draw stores" : "",
                        si && si->uses_gmem ? ", gmem" : "");
                    nlog++;
                }
            }
    }
}

static void texture_info(int stage, ShaderInfo *si, int i, VkDescriptorImageInfo *out, float sc[2], uint32_t wh[2], float fr[2]) {
    ShaderTexture *st_ = &si->tex[i];
    if (st_->type == TEXTYPE_BUFFER) {  // (bound by stage_set as a texel buffer)
        sc[0] = sc[1] = fr[0] = fr[1] = 1; wh[0] = wh[1] = 0;
        *out = (VkDescriptorImageInfo){vk_default_sampler(true), vk_dummy_view(TEXTYPE_2D), VK_IMAGE_LAYOUT_GENERAL};
        return;
    }
    int slot = ((int)st_->handle_offset - 0x20) / 8;  // 64-bit handles from offset 0x20
    uint64_t h = (slot >= 0 && slot < 32) ? st.tex[stage][slot] : (slot >= 32 && slot < 40) ? st.img[stage][slot - 32] : 0;
    VkImageView view = VK_NULL_HANDLE;
    VkSampler smp = VK_NULL_HANDLE;
    uint32_t tic = h & 0xFFFFF, tsc = (uint32_t)(h >> 20) & 0xFFF;
    sc[0] = sc[1] = 1;
    wh[0] = wh[1] = 0;
    fr[0] = fr[1] = 1;
    NvnTexEntry *ent = NULL;  // (shadow slots: what the view came from)
    if (h && st.tpool && tic < (uint32_t)st.tpool->count) {
        NvnTexEntry *e = ent = &((NvnTexEntry *)st.tpool->entries)[tic];
        if (e->tex) {
            // Per-frame memo: ~2400 lookups per overworld frame recomputed the view (format / range math, cache
            // probe). The first lookup of a frame still runs vk_view (upload check); a view that may have been
            // destroyed (eviction, image re-created) bumps vk_view_gen. LARECOMP_VK_NO_TEX_MEMO=1 disables.
            extern uint32_t vk_view_gen;
            extern uint64_t vk_frame_counter(void);
            static int nomemo = -1;
            if (nomemo < 0) nomemo = getenv("LARECOMP_VK_NO_TEX_MEMO") != NULL;
            static struct { NvnTexture *tex; uint64_t vh, frame; uint32_t gen; uint8_t type, has_view; VkImageView view; } memo[1024];
            uint64_t vh = e->has_view ? hash_words(0, &e->view, sizeof e->view) : 0, frame = vk_frame_counter();
            uint32_t ms = (uint32_t)((((uintptr_t)e->tex >> 4) ^ vh ^ (uint64_t)st_->type * 0x9E3779B97F4A7C15ull) & 1023);
            // (MUA3) a button prompt drawn on one player's HUD: cmdbuf.c icons_bind put that player's set + 1 in bits
            // 56-57 of the handle; it is drawn from a private copy holding that set (textures.c vk_prompt_variant)
            int pset = (int)((h >> 56) & 3) - 1;
            NvnTexture *pvar = pset >= 0 ? vk_prompt_variant(e->tex, pset) : e->tex;            if (pvar != e->tex) {
                view = vk_view(pvar, &e->view, e->has_view, false, st_->type);
            } else if (!nomemo && memo[ms].tex == e->tex && memo[ms].vh == vh && memo[ms].frame == frame && memo[ms].gen == vk_view_gen &&
                memo[ms].type == st_->type && memo[ms].has_view == e->has_view) {
                view = memo[ms].view;
            } else {
                view = vk_view(naliases ? alias_read(e->tex) : e->tex, &e->view, e->has_view, false, st_->type);
                memo[ms].tex = e->tex; memo[ms].vh = vh; memo[ms].frame = frame; memo[ms].gen = vk_view_gen;
                memo[ms].type = (uint8_t)st_->type; memo[ms].has_view = e->has_view; memo[ms].view = view;
            }
            renderer_texture_scale(e->tex, &sc[0], &sc[1]);
            renderer_texture_fraction(e->tex, &fr[0], &fr[1]);
            wh[0] = e->tex->width; wh[1] = e->tex->height;
            for (int k = 0; k < nfeedback; k++)
                if (e->tex == feedback_tex[k] && (st_->type == TEXTYPE_2D || st_->type == TEXTYPE_2D_ARRAY)) {
                    view = feedback_view[k];
                    if (st_->type == TEXTYPE_2D_ARRAY) view = vk_dummy_view(TEXTYPE_2D_ARRAY);  // (2D snapshot as array: rare)
                }
        } else if (e->dead_format) {
            nvn_dead_slot_sampled(e, tic);
        }
    }
    if (h && st.spool && tsc < (uint32_t)st.spool->count) {
        NvnSamplerDesc *sd = &((NvnSamplerDesc *)st.spool->entries)[tsc];
        // (texture upscaling: character textures sampled smoothly, textures.c vk_sampler_smooth)
        TexBackend *tb = ent && ent->tex ? (TexBackend *)ent->tex->backend : NULL;
        extern VkSampler vk_sampler_smooth(NvnSamplerDesc *d);
        smp = tb && tb->up_state == 3 && !st_->shadow ? vk_sampler_smooth(sd) : vk_sampler(sd);
    }
    if (st_->shadow)
        shadow_slot_check(stage, st_, i, h, tic, ent, ent && ent->tex ? (naliases ? alias_read(ent->tex) : ent->tex) : NULL, &view);
    if (!view) view = vk_dummy_view(st_->type);
    if (!smp) smp = vk_default_sampler(true);
    *out = (VkDescriptorImageInfo){smp, view, VK_IMAGE_LAYOUT_GENERAL};
}

// Writes the descriptor set of one stage. gx..gz: compute group counts (driver constants).
// pre_ii: texture descriptors already resolved by the caller (draw: fragment textures, needed earlier for the
// viewport decision), or NULL.
static float g_mirror_w;  // mirror mode's composite: its render target width (rscale[65].x; 0 otherwise)

// (set reuse) what a set holds, one entry per descriptor written, in stage_set's order (fixed per program)
typedef struct { uint32_t binding, type; uint64_t a, b, c; } SetEnt;
typedef struct SetCache { uint64_t seq; uint32_t view_gen, ds_gen; int n; VkDescriptorSet set; SetEnt e[MAX_BIND]; } SetCache;

// dyn / ndyn: the set's dynamic offsets are appended at dyn[*ndyn] (binding order, as vkCmdBindDescriptorSets takes
// them); NULL for programs without dynamic buffers (compute).
// SwitchRecomp: compute shaders translated by the Ryujinx translator (ryu_compute). A storage slot is its own binding, at
// the bound address rounded down to 256 (the translator's "sbuf_align": it takes offsets from there), in the fast copy.
#define RYU_SBUF_BINDING 64
#define RYU_SUPPORT_BINDING 22
static VkDescriptorBufferInfo ryu_sbuf_info(int slot) {
    uint64_t a = sbufs(5)[slot].addr, sz = sbufs(5)[slot].size;
    if (a >= HEAP_BASE && sz) {
        uint64_t off = a - HEAP_BASE, base = off & ~255ull;
        for (int i = 0; i < gfast_n; i++)
            if (base >= gfast_cp[i].srcOffset && off + sz <= gfast_cp[i].srcOffset + gfast_cp[i].size)
                return (VkDescriptorBufferInfo){gfast_buf, gfast_cp[i].dstOffset + (base - gfast_cp[i].srcOffset), sz + (off - base)};
    }
    static uint32_t zero[1024];
    VkSpan s = vk_transient_copy(zero, sizeof zero, 256);
    return (VkDescriptorBufferInfo){s.buf, s.off, sizeof zero};
}
// (geometry stage) A storage slot in place, in its heap chunk: the stage stores to memory the material pass's indirect draws
// read, in GPU order. c[0] holds the slots' addresses at 0x410 + 16 i.
// The culling stage's counters and triangle lists are the GPU's alone: a device-local window of the heap holds them (an atomic per
// triangle across PCIe to the imported heap took a frame to 200 ms). The arguments the game wrote are copied in before the stage's
// first draw over them in a submission (las_gs_prepare); the list needs no copy.
#define GSM_SIZE (64ull << 20)
static VkBuffer gsm_buf; static VmaAllocation gsm_mem;
static uint64_t gsm_base;  // heap address of the window's start (0: none yet)
static struct { uint64_t lo, hi; } gsm_copied[64]; static int gsm_ncopied; static uint64_t gsm_seq;
static inline bool gsm_has(uint64_t a) { return gsm_base && a >= gsm_base && a - gsm_base < GSM_SIZE; }
static void gsm_place(uint64_t a) {
    if (!gsm_buf) {
        VkBufferCreateInfo bi = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = GSM_SIZE,
                                 .usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT | VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT};
        VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE};
        VK_CHECK(vmaCreateBuffer(g_vk.vma, &bi, &ai, &gsm_buf, &gsm_mem, NULL));
    }
    if (!gsm_has(a)) {
        uint64_t nb = a & ~(GSM_SIZE - 1);  // (counters and lists sit a few MB apart: a window on its own size's boundary holds both)
        LOG("[gs] culling window at %llx (was %llx)\n", (unsigned long long)nb, (unsigned long long)gsm_base);
        gsm_base = nb;
    }
}
static VkDescriptorBufferInfo ryu_gs_sbuf_info(int slot) {
    uint64_t a = st.sbuf[2][slot].addr, sz = st.sbuf[2][slot].size;
    if (a && sz && gsm_buf && gsm_has(a)) {
        uint64_t base = a & ~255ull, o = base - gsm_base, r = sz + (a - base);
        if (o + r > GSM_SIZE) r = GSM_SIZE - o;
        return (VkDescriptorBufferInfo){gsm_buf, o, r};
    }
    if (a >= HEAP_BASE && sz && gc_lazy && gc_shift) {
        uint64_t off = a - HEAP_BASE, base = off & ~255ull;
        int k = (int)(base >> gc_shift);
        uint64_t in = base - ((uint64_t)k << gc_shift);
        if (k < gc_n && (gc[k].buf || gc_import(k)) && in + (off - base) + sz <= gc[k].size)
            return (VkDescriptorBufferInfo){gc[k].buf, in, sz + (off - base)};
        static int warned;
        if (warned++ < 8) LOG("[gs] storage slot %d %llx+%llu is not inside one chunk: its stores are lost\n", slot, (unsigned long long)a, (unsigned long long)sz);
    }
    static uint32_t zero[1024];
    VkSpan s = vk_transient_copy(zero, sizeof zero, 256);
    return (VkDescriptorBufferInfo){s.buf, s.off, sizeof zero};
}
static VkDescriptorBufferInfo ryu_gs_c0_info(void) {
    uint32_t drv[0x800 / 4] = {0};
    for (int i = 0; i < 16; i++) {
        uint32_t *e = &drv[(0x410 + 16 * i) / 4];
        e[0] = (uint32_t)st.sbuf[2][i].addr; e[1] = (uint32_t)(st.sbuf[2][i].addr >> 32); e[2] = (uint32_t)st.sbuf[2][i].size;
    }
    return ubo_span(vk_transient_copy(drv, sizeof drv, 256), sizeof drv);
}
static VkDescriptorBufferInfo ryu_support_info(void) {
    static float sb[100][4];  // (SupportBuffer.cs: everything 0 but the render scales, at row 12)
    static uint64_t seq;
    static VkDescriptorBufferInfo info;
    uint64_t pending = vk_pending_seq();
    // Keep the same immutable uniform binding for every dispatch in this submission.
    if (seq != pending || !info.buffer) {
        if (!sb[12][0]) for (int i = 0; i < 73; i++) sb[12 + i][0] = 1.0f;
        info = ubo_span(vk_transient_copy(sb, sizeof sb, 256), sizeof sb);
        seq = pending;
    }
    return info;
}

static VkDescriptorSet stage_set(Prog *p, VkDescriptorSetLayout layout, uint32_t set, int stage, ShaderInfo *si, const float *rscale_row0,
                                 const float tint[RECOLOUR_TINT_FLOATS], uint32_t gx, uint32_t gy, uint32_t gz, const VkDescriptorImageInfo *pre_ii,
                                 uint32_t *dyn, uint32_t *ndyn) {
    VkWriteDescriptorSet w[MAX_BIND];
    VkDescriptorBufferInfo bi[MAX_BIND];
    VkDescriptorImageInfo ii[MAX_BIND];
    VkBufferView tbv[MAX_BIND];
    uint32_t dbind[MAX_BIND], doff[MAX_BIND];
    int n = 0, nd = 0;
    int sg = stage == 1 ? 1 : 0;
    bool lean = cbuf_lean();
    float rs[66][4];  // ([65]: mirror mode, renderer.m) (lean: only rows 0, 1..ntex and 65 are set and read)
    if (!lean) memset(rs, 0, sizeof rs);
    rs[0][0] = rs[0][1] = 1; rs[0][2] = rs[0][3] = 0;
    if (rscale_row0) memcpy(rs[0], rscale_row0, 16);
    rs[65][0] = g_mirror_w; rs[65][1] = rs[65][2] = rs[65][3] = 0;
    // (VK_PROF, compute) each binding's CPU time: a set over 5 ms logs its slow bindings ([slowset])
    uint64_t sl_t0 = prof && stage == 5 ? SDL_GetTicksNS() : 0, sl_ns[MAX_BIND], sl_last = sl_t0;
    uint32_t sl_bind[MAX_BIND], sl_type[MAX_BIND]; int sl_n = 0;
#define SL_MARK(bd, ty) do { if (sl_t0 && sl_n < MAX_BIND) { uint64_t _q = SDL_GetTicksNS(); sl_ns[sl_n] = _q - sl_last; sl_bind[sl_n] = (bd); sl_type[sl_n] = (ty); sl_n++; sl_last = _q; } } while (0)
    for (int i = 0; i < p->nbinds; i++) {
        VkBindingInfo *b = &p->binds[i];
        if (b->set != set) continue;
        if (sl_t0) sl_last = SDL_GetTicksNS();
        w[n] = (VkWriteDescriptorSet){.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstBinding = b->binding,
                                      .descriptorCount = 1, .descriptorType = b->type};
        if (b->type == VK_DESCRIPTOR_TYPE_STORAGE_IMAGE && b->binding >= IMG_BINDING) {  // SwitchRecomp: SUST
            extern VkImageView vk_storage_view(NvnTexture *t, int textype);
            int k = (int)b->binding - IMG_BINDING, islot = ((int)si->img[k].handle_offset - 0x120) / 8;
            uint64_t h = islot >= 0 && islot < 8 ? st.img[stage][islot] : 0;
            uint32_t tic = h & 0xFFFFF;
            NvnTexture *t = h && st.tpool && tic < (uint32_t)st.tpool->count ? ((NvnTexEntry *)st.tpool->entries)[tic].tex : NULL;
            VkImageView v = t ? vk_storage_view(t, si->img[k].type) : VK_NULL_HANDLE;
            if (!v) continue;  // (nothing bound: nothing to write to)
            ii[n] = (VkDescriptorImageInfo){VK_NULL_HANDLE, v, VK_IMAGE_LAYOUT_GENERAL};
            w[n].pImageInfo = &ii[n];
        } else if (b->type == VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER && b->binding >= 32) {
            int ti = (int)b->binding - 32;
            tbv[n] = ti < si->ntex ? texel_view_for(stage, si, ti) : texel_dummy(0);
            if (ti < 64) {
                tex_sc[sg][ti][0] = tex_sc[sg][ti][1] = tex_fr[sg][ti][0] = tex_fr[sg][ti][1] = 1;
                tex_wh[sg][ti][0] = tex_wh[sg][ti][1] = 0;
            }
            w[n].pTexelBufferView = &tbv[n];
        } else if (b->type == VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER && b->binding >= 32) {
            int ti = (int)b->binding - 32;
            float sc[2], fr[2]; uint32_t wh[2];
            if (ti < si->ntex && pre_ii && ti < 64) {
                ii[n] = pre_ii[ti]; sc[0] = tex_sc[sg][ti][0]; sc[1] = tex_sc[sg][ti][1]; wh[0] = tex_wh[sg][ti][0]; wh[1] = tex_wh[sg][ti][1];
                fr[0] = tex_fr[sg][ti][0]; fr[1] = tex_fr[sg][ti][1];
            }
            else if (ti < si->ntex) { uint64_t q0 = prof ? SDL_GetTicksNS() : 0; texture_info(stage, si, ti, &ii[n], sc, wh, fr); if (prof) prof_sets_tx += SDL_GetTicksNS() - q0; }
            else { ii[n] = (VkDescriptorImageInfo){vk_default_sampler(true), vk_dummy_view(TEXTYPE_2D), VK_IMAGE_LAYOUT_GENERAL}; sc[0] = sc[1] = 1; wh[0] = wh[1] = 0; fr[0] = fr[1] = 1; }
            if (ti < 64) {
                tex_sc[sg][ti][0] = sc[0]; tex_sc[sg][ti][1] = sc[1];
                tex_wh[sg][ti][0] = wh[0]; tex_wh[sg][ti][1] = wh[1];
                tex_fr[sg][ti][0] = fr[0]; tex_fr[sg][ti][1] = fr[1];
            }
            w[n].pImageInfo = &ii[n];
        } else if (b->type == VK_DESCRIPTOR_TYPE_STORAGE_BUFFER && b->binding >= RYU_SBUF_BINDING && b->binding < RYU_SBUF_BINDING + 16) {
            bi[n] = stage == 2 ? ryu_gs_sbuf_info((int)b->binding - RYU_SBUF_BINDING) : ryu_sbuf_info((int)b->binding - RYU_SBUF_BINDING);
            w[n].pBufferInfo = &bi[n];
        } else if (stage == 2 && is_ubo(b->type) && b->binding == 0) {
            bi[n] = ryu_gs_c0_info();
            w[n].pBufferInfo = &bi[n];
        } else if (is_ubo(b->type) && b->binding == RYU_SUPPORT_BINDING) {
            bi[n] = ryu_support_info();
            w[n].pBufferInfo = &bi[n];
        } else if (is_ubo(b->type) && b->binding < 17) {
            uint64_t q0 = prof ? SDL_GetTicksNS() : 0;
            bi[n] = cbuf_info(stage, si, (int)b->binding, gx, gy, gz);
            if (prof) prof_sets_cb += SDL_GetTicksNS() - q0;
            w[n].pBufferInfo = &bi[n];
        } else if (b->type == VK_DESCRIPTOR_TYPE_STORAGE_BUFFER || b->type == VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC) {
            bi[n] = b->binding == GFAST_BUFFER_INDEX ? gfast_info() : gmem_info();
            w[n].pBufferInfo = &bi[n];
        } else {
            continue;  // rscale / tint: written below, once the textures (and their scales) are known
        }
        SL_MARK(b->binding, (uint32_t)b->type);
        n++;
    }
    for (int i = 0; i < p->nbinds; i++) {
        VkBindingInfo *b = &p->binds[i];
        if (b->set != set || !is_ubo(b->type) || (b->binding != 18 && b->binding != 19 && b->binding != GMAP_BUFFER_INDEX)) continue;
        if (sl_t0) sl_last = SDL_GetTicksNS();
        w[n] =(VkWriteDescriptorSet){.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstBinding = b->binding,
                                      .descriptorCount = 1, .descriptorType = b->type};
        if (b->binding == GMAP_BUFFER_INDEX) {  // (compute) this dispatch's fast-copy table: gfast_prepare
            bi[n] = ubo_span(vk_transient_copy(gmap_tab, sizeof gmap_tab, 256), sizeof gmap_tab);
        } else if (b->binding == 18) {
            for (int t = 0; t < si->ntex && t < 64; t++) {  // scale x, y, content part x, y
                rs[1 + t][0] = tex_sc[sg][t][0]; rs[1 + t][1] = tex_sc[sg][t][1]; rs[1 + t][2] = tex_fr[sg][t][0]; rs[1 + t][3] = tex_fr[sg][t][1];
            }
            if (lean) bi[n] = ubo_span(rscale_dedupe(sg, (const float (*)[4])rs, si->ntex < 64 ? si->ntex : 64), sizeof rs);
            else bi[n] = ubo_span(copy_dedupe(sg ? DEDUPE_RSCALE_F : DEDUPE_RSCALE_V, rs, sizeof rs, 256), sizeof rs);
        } else {
            float zero[RECOLOUR_TINT_FLOATS] = {0};
            bi[n] = ubo_span(copy_dedupe(DEDUPE_TINT, tint ? tint : zero, sizeof zero, 256), sizeof zero);
        }
        w[n].pBufferInfo = &bi[n];
        SL_MARK(b->binding, 1000 + (uint32_t)b->type);
        n++;
    }
    uint64_t sl_mid = sl_t0 ? SDL_GetTicksNS() : 0;
    // dynamic buffers: the offset moves to the bind (the descriptor keeps buffer and range)
    for (int i = 0; i < n; i++)
        if (w[i].descriptorType == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC || w[i].descriptorType == VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC) {
            int j = nd++;  // (insertion by binding: the order vkCmdBindDescriptorSets takes the offsets in)
            while (j > 0 && dbind[j - 1] > w[i].dstBinding) { dbind[j] = dbind[j - 1]; doff[j] = doff[j - 1]; j--; }
            dbind[j] = w[i].dstBinding;
            doff[j] = (uint32_t)bi[i].offset;
            bi[i].offset = 0;
        }
    if (nd) {
        if (!dyn || !ndyn) FATAL("stage_set: dynamic buffers without an offset array\n");
        memcpy(dyn + *ndyn, doff, (size_t)nd * sizeof doff[0]);
        *ndyn += (uint32_t)nd;
    }
    extern uint32_t vk_view_gen;
#define SL_REPORT(how) do { if (sl_t0) { uint64_t _e = SDL_GetTicksNS(); static int _nl; \
        if (_e - sl_t0 > 5000000 && _nl < 300) { _nl++; \
            LOG("[slowset] cs %llx %.1f ms (%s; bindings %.1f, after %.1f):", (unsigned long long)st.program->stages[5].code_addr, \
                (_e - sl_t0) / 1e6, how, (sl_mid - sl_t0) / 1e6, (_e - sl_mid) / 1e6); \
            for (int _k = 0; _k < sl_n; _k++) if (sl_ns[_k] > 500000) LOG(" b%u/t%u %.1f", sl_bind[_k], sl_type[_k], sl_ns[_k] / 1e6); \
            LOG("\n"); } } } while (0)
    SetCache *c = NULL;
    SetEnt e[MAX_BIND];
    if (p->reuse && set < 2) {  // the same contents as this program's last set of this index: bind that one again
        static int ways = -1;  // SWR_LAS_SETS_X=0: one remembered set per program and index (the old behaviour)
        if (ways < 0) { const char *s = getenv("SWR_LAS_SETS_X"); ways = s && s[0] == '0' ? 1 : 6; }
        if (!p->scache[set]) p->scache[set] = calloc((size_t)ways, sizeof *p->scache[set]);
        SetCache *cw = p->scache[set];
        c = cw;
        memset(e, 0, (size_t)n * sizeof e[0]);  // (padding: compared with memcmp)
        for (int i = 0; i < n; i++) {
            e[i].binding = w[i].dstBinding;
            e[i].type = (uint32_t)w[i].descriptorType;
            if (w[i].pTexelBufferView) {
                e[i].a = (uint64_t)(uintptr_t)tbv[i];
            } else if (w[i].pImageInfo) {
                e[i].a = (uint64_t)(uintptr_t)ii[i].sampler; e[i].b = (uint64_t)(uintptr_t)ii[i].imageView; e[i].c = (uint64_t)ii[i].imageLayout;
            } else {
                e[i].a = (uint64_t)(uintptr_t)bi[i].buffer; e[i].b = bi[i].offset; e[i].c = bi[i].range;
            }
        }
        uint64_t pseq = vk_pending_seq();
        for (int k = 0; k < ways; k++) {
            SetCache *q = &cw[k];
            if (q->set && q->seq == pseq && q->view_gen == vk_view_gen && q->ds_gen == ds_gen && q->n == n &&
                !memcmp(q->e, e, (size_t)n * sizeof e[0])) {
                prof_sets_reused++;
                SL_REPORT("reused");
                return q->set;
            }
        }
        if (ways > 1) {  // miss: replace a stale entry (older submission) if any, else the next in turn
            int pick = -1;
            for (int k = 0; k < ways && pick < 0; k++) if (!cw[k].set || cw[k].seq != pseq) pick = k;
            if (pick < 0) pick = p->scnext[set]++ % ways;
            c = &cw[pick];
        }
    }
    uint64_t q0 = prof ? SDL_GetTicksNS() : 0;
    VkDescriptorSet ds = vk_alloc_set(layout);
    uint64_t q1 = prof ? SDL_GetTicksNS() : 0;
    for (int i = 0; i < n; i++) w[i].dstSet = ds;
    if (n) rec_UpdateDescriptorSets((uint32_t)n, w);
    if (prof) { prof_sets_al += q1 - q0; prof_sets_up += SDL_GetTicksNS() - q1; }
    prof_sets_new++;
    if (c) {
        c->set = ds; c->seq = vk_pending_seq(); c->view_gen = vk_view_gen; c->ds_gen = ds_gen; c->n = n;
        memcpy(c->e, e, (size_t)n * sizeof e[0]);
    }
    SL_REPORT("new");
    return ds;
}

// ================================================================== compute
typedef struct { Prog p; ShaderInfo *si; VkPipeline pipe; uint32_t local[3]; uint64_t code; ShaderKey key;
                 bool ryu; uint16_t ryu_storage_slots; uint64_t hash; uint8_t *rcode; size_t rcode_n; uint32_t rc1_n;
                 const uint8_t *tcode; size_t tmax; uint32_t tc1; } CsProg;

// SwitchRecomp: a shader too large for GLSL goes through the Ryujinx translator (xlate/ac_xlate.exe): SPIR-V with real
// structured control flow, which the driver builds in seconds. Translated once: cache/xlate/ keeps the result.
#define RYU_CS_VERSION "v1"
#define RYU_GLSL_LIMIT 150000  // (159 KB already sat building for over two minutes on the GLSL path, its dispatches skipped)
// SwitchRecomp: the translator runs through the bundled, Microsoft-signed .NET host (runtime\dotnet\dotnet.exe
// xlate\ac_xlate.dll): ac_xlate.exe is .NET's small unsigned launcher stub, which players' antivirus kept removing.
// Same program, same output. Without the bundled runtime, the stub as before.
static const char *ryu_tool(void) {
    static const char *t;
    if (!t) {
        FILE *f = fopen("runtime/dotnet/dotnet.exe", "rb"), *g = fopen("xlate/ac_xlate.dll", "rb");
        t = f && g ? "runtime\\dotnet\\dotnet.exe xlate\\ac_xlate.dll" : "xlate\\ac_xlate.exe";
        if (f) fclose(f);
        if (g) fclose(g);
        LOG("[shader] Ryujinx translator: %s\n", t);
    }
    return t;
}
// SwitchRecomp: the Ryujinx translator inlines a VOTE.ALL ballot into every use, so a use inside
// "if (lane == leader)" re-runs the ballot with only the leader active. The game's warp-aggregated
// atomics (one atomic add of popcount(ballot) * n, then each lane takes base + its rank) then
// reserve 1 lane's worth of slots instead of the whole warp's, the next warp writes over the same
// slots, and compute-built particle quads mix corners from different sparks (Star-Lord's heavy
// attack wedges, crate debris). Here a subgroup ballot(true) in a block whose only predecessor
// already ran the same ballot becomes a copy of that earlier result (it dominates, and that is
// the value the game's single VOTE produced). SWR_RYU_BALLOT_FIX=0 turns it off.
static int ryu_fix_ballots(uint32_t *d, size_t n) {
    const char *e = getenv("SWR_RYU_BALLOT_FIX");
    if ((e && *e == '0') || n < 5) return 0;
    uint32_t bound = d[3];
    if (bound > (1u << 22)) return 0;
    uint8_t *preds = calloc(bound, 1);
    uint32_t *avail = calloc(bound, sizeof *avail);   // label -> ballot id available on entry (0: none)
    uint32_t *is_true = calloc((bound + 31) / 32, 4);
    if (!preds || !avail || !is_true) { free(preds); free(avail); free(is_true); return 0; }
    #define RYU_PRED(l) do { if ((l) < bound && preds[(l)] < 255) preds[(l)]++; } while (0)
    for (size_t i = 5; i < n; ) {
        uint32_t wc = d[i] >> 16, op = d[i] & 0xFFFF;
        if (!wc || i + wc > n) break;
        if (op == 41 && wc == 3 && d[i + 2] < bound) is_true[d[i + 2] / 32] |= 1u << (d[i + 2] % 32);  // OpConstantTrue
        if (op == 249 && wc >= 2) RYU_PRED(d[i + 1]);                                                  // OpBranch
        if (op == 250 && wc >= 4) { RYU_PRED(d[i + 2]); if (d[i + 3] != d[i + 2]) RYU_PRED(d[i + 3]); } // OpBranchConditional
        if (op == 251 && wc >= 3) { RYU_PRED(d[i + 2]); for (uint32_t k = 4; k < wc; k += 2) RYU_PRED(d[i + k]); }  // OpSwitch (may overcount: safe)
        i += wc;
    }
    #undef RYU_PRED
    int fixed = 0;
    uint32_t cur = 0, have = 0, scope = 0;
    for (size_t i = 5; i < n; ) {
        uint32_t wc = d[i] >> 16, op = d[i] & 0xFFFF;
        if (!wc || i + wc > n) break;
        if (op == 248 && wc == 2) {                       // OpLabel
            cur = d[i + 1];
            have = cur < bound && preds[cur] == 1 ? avail[cur] : 0;
        } else if (op == 54) {                            // OpFunction
            cur = have = 0;
        } else if (op == 339 && wc == 5 && d[i + 4] < bound && (is_true[d[i + 4] / 32] >> (d[i + 4] % 32) & 1)) {  // OpGroupNonUniformBallot %type %id %scope %true
            if (have && d[i + 3] == scope) {
                uint32_t type = d[i + 1], id = d[i + 2];
                d[i] = (4u << 16) | 83; d[i + 1] = type; d[i + 2] = id; d[i + 3] = have;  // OpCopyObject %type %id %have
                d[i + 4] = (1u << 16) | 0;                                                 // OpNop
                fixed++;
            } else {
                have = d[i + 2]; scope = d[i + 3];
            }
        } else if (op == 250 && wc >= 4 && have) {        // OpBranchConditional: the targets inherit the ballot
            if (d[i + 2] < bound) avail[d[i + 2]] = have;
            if (d[i + 3] < bound) avail[d[i + 3]] = have;
        } else if (op == 249 && wc >= 2 && have && d[i + 1] < bound) {
            avail[d[i + 1]] = have;
        }
        i += wc;
    }
    free(preds); free(avail); free(is_true);
    return fixed;
}

static uint32_t *ryu_read(const char *path, size_t *nwords) {
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    uint32_t *d = n > 20 && n % 4 == 0 ? malloc((size_t)n) : NULL;
    if (d && fread(d, 1, (size_t)n, f) != (size_t)n) { free(d); d = NULL; }
    fclose(f);
    if (d && d[0] != 0x07230203) { free(d); d = NULL; }
    if (d) {
        *nwords = (size_t)n / 4;
        int fixed = ryu_fix_ballots(d, *nwords);
        if (fixed) LOG("[xlate] %s: %d re-run ballot(s) inside a branch now reuse the earlier vote\n", path, fixed);
    }
    return d;
}
static uint32_t *ryu_compute(CsProg *cp, size_t *nwords) {
    extern int swr_las_run_hidden(char *cmdline, unsigned timeout_ms);
    static const char *const tn[] = {"1d", "2d", "3d", "cube", "2darray", "cubearray", "1darray", "buffer", "2dms"};
    char key[64], path[128], job[128], code[128];
    snprintf(key, sizeof key, RYU_CS_VERSION "_%016llx_%x", (unsigned long long)cp->hash, cp->key.buffer_targets);
    snprintf(path, sizeof path, "cache/xlate/%s.spv", key);
    uint32_t *d = ryu_read(path, nwords);
    if (d) return d;
    if (!cp->rcode) return NULL;
    mkdir("cache", 0755); mkdir("cache/xlate", 0755);
    snprintf(code, sizeof code, "cache/xlate/%s.bin", key);
    snprintf(job, sizeof job, "cache/xlate/%s.job.json", key);
    FILE *f = fopen(code, "wb");
    if (!f) return NULL;
    fwrite(cp->rcode, 1, cp->rcode_n, f);
    fclose(f);
    f = fopen(job, "w");
    if (!f) return NULL;
    fprintf(f, "[{\"key\":\"%s\",\"stage\":\"cs\",\"code\":\"%s\",\"debug\":false,\"softfloat64\":true,\"sbuf_align\":256,\"shared\":49152,\"local\":[%u,%u,%u],\"tex\":{",
            key, code, cp->local[0], cp->local[1], cp->local[2]);
    for (int i = 0, first = 1; i < cp->si->ntex; i++) {
        const ShaderTexture *t = &cp->si->tex[i];
        if (t->is_image || t->bindless || t->type > TEXTYPE_2D_MS) continue;
        fprintf(f, "%s\"%u\":{\"type\":\"%s\",\"index\":%d}", first ? "" : ",", t->handle_offset, tn[t->type], i);
        first = 0;
    }
    fprintf(f, "},\"c1\":\"");
    for (uint32_t i = 0; i < cp->rc1_n; i++) fprintf(f, "%02X", cp->rcode[cp->rcode_n + i]);
    fprintf(f, "\"}]\n");
    fclose(f);
    char cmd[320];
    snprintf(cmd, sizeof cmd, "%s %s cache/xlate", ryu_tool(), job);
    uint64_t t0 = SDL_GetTicksNS();
    int rc = swr_las_run_hidden(cmd, 120000);
    d = rc == 0 ? ryu_read(path, nwords) : NULL;
    LOG("[compute] cs %llx: Ryujinx translator exit %d, %s, %.1f s\n", (unsigned long long)cp->code, rc, d ? "SPIR-V ready" : "no SPIR-V", (double)(SDL_GetTicksNS() - t0) / 1e9);
    return d;
}

static uint32_t *ryu_gs(Prog *p, size_t *nwords) {
    extern int swr_las_run_hidden(char *cmdline, unsigned timeout_ms);
    static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;  // (programs sharing this shader build on several workers)
    char key[64], path[128], job[128], code[128], cmd[320];
    snprintf(key, sizeof key, "v3gs_%016llx", (unsigned long long)p->gs_hash);
    snprintf(path, sizeof path, "cache/xlate/%s.spv", key);
    pthread_mutex_lock(&lock);
    uint32_t *d = ryu_read(path, nwords);
    if (d) { pthread_mutex_unlock(&lock); return d; }
    mkdir("cache", 0755); mkdir("cache/xlate", 0755);
    snprintf(code, sizeof code, "cache/xlate/%s.bin", key);
    snprintf(job, sizeof job, "cache/xlate/%s.job.json", key);
    FILE *f = fopen(code, "wb");
    if (!f) { pthread_mutex_unlock(&lock); return NULL; }
    fwrite(p->gcode, 1, p->gcode_n, f);
    fclose(f);
    f = fopen(job, "w");
    if (!f) { pthread_mutex_unlock(&lock); return NULL; }
    fprintf(f, "[{\"key\":\"%s\",\"stage\":\"gs\",\"code\":\"%s\",\"debug\":false,\"softfloat64\":true,\"sbuf_align\":256}]\n", key, code);
    fclose(f);
    snprintf(cmd, sizeof cmd, "%s %s cache/xlate", ryu_tool(), job);
    int rc = swr_las_run_hidden(cmd, 120000);
    d = rc == 0 ? ryu_read(path, nwords) : NULL;
    LOG("[shader] geometry shader %llx: Ryujinx translator exit %d, %s\n", (unsigned long long)p->code_gs, rc, d ? "SPIR-V ready" : "no SPIR-V");
    pthread_mutex_unlock(&lock);
    return d;
}

// SwitchRecomp (experiment, off): SWR_LAS_RYU_CS=<hash>,<hash> sends those compute shaders through the Ryujinx
// translator (a failed translation falls back to GLSL). Tried 2026-11-17 on MUA3's light-grid shaders
// (5f0b5ab6e87d8995, 337be88cfd352149): each ran ~30% faster (0.6 -> 0.4 ms), but the lighting pass that reads the
// grid went from 2.5 to 5.4 ms (spikes to 22 ms) - its output differs from ours - so it stays off.
static bool ryu_forced(uint64_t hash) {
    static uint64_t force[16]; static int nforce = -1;
    if (nforce < 0) {
        const char *p = getenv("SWR_LAS_RYU_CS");
        if (!p) p = "0";
        nforce = 0;
        if (strcmp(p, "0")) for (; *p && nforce < 16;) { char *e; force[nforce++] = strtoull(p, &e, 16); if (e == p) break; p = e; while (*p == ',') p++; }
    }
    for (int i = 0; i < nforce; i++) if (force[i] && force[i] == hash) return true;
    return false;
}

static void build_compute(void *arg) {
    CsProg *cp = arg;
    uint64_t t0 = SDL_GetTicksNS();
    int bs = build_begin("pipeline cs", cp->code, 0);
    size_t n = 0;
    // SwitchRecomp: MUA3's largest compute programs (about 12000 instructions) take the NVIDIA compiler over 10 minutes and
    // most of the system's memory through GLSL, then fail: the Ryujinx translator instead. SWR_LAS_NO_RYU=1: their dispatches
    // are skipped. SWR_LAS_BIG_CS=1 tries GLSL anyway.
    uint32_t *spv = NULL;
    if (ryu_forced(cp->hash) && cp->rcode && !getenv("SWR_LAS_NO_RYU")) {
        spv = ryu_compute(cp, &n);
        LOG("[compute] cs %llx (%016llx): Ryujinx translator %s\n", (unsigned long long)cp->code, (unsigned long long)cp->hash,
            spv ? "used" : "failed, GLSL instead");
        if (spv) cp->ryu = true;
    }
    bool glsl_forced = false;
    {   // SwitchRecomp (test): SWR_LAS_GLSL_CS=<hash>: that program goes through GLSL whatever its size
        const char *g = getenv("SWR_LAS_GLSL_CS");
        glsl_forced = g && strtoull(g, NULL, 16) == cp->hash;
        if (g && !glsl_forced && cp->si->msl && strlen(cp->si->msl) > RYU_GLSL_LIMIT)
            LOG("[compute] cs %llx hash %016llx: not the forced %s\n", (unsigned long long)cp->code, (unsigned long long)cp->hash, g);
        if (glsl_forced) LOG("[compute] cs %llx (%016llx): GLSL forced\n", (unsigned long long)cp->code, (unsigned long long)cp->hash);
    }
    if (spv) {
    } else if (cp->si->msl && strlen(cp->si->msl) > RYU_GLSL_LIMIT && !getenv("SWR_LAS_BIG_CS") && !glsl_forced) {
        spv = getenv("SWR_LAS_NO_RYU") ? NULL : ryu_compute(cp, &n);
        if (!spv) {
            LOG("[compute] cs %llx: %zu KB of GLSL, too large to build: its dispatches are skipped\n", (unsigned long long)cp->code, strlen(cp->si->msl) >> 10);
            atomic_store(&cp->p.state, 2);
            build_end(bs);
            return;
        }
        cp->ryu = true;
    } else spv = vk_glsl_to_spirv(cp->si->msl, STAGE_COMPUTE, "cs", &n);
    if (!spv) { atomic_store(&cp->p.state, 2); build_end(bs); return; }
    free(cp->rcode); cp->rcode = NULL;
    if (!cp->ryu && n > 150000 && !getenv("SWR_LAS_INLINE_BIG_CS")) {  // SwitchRecomp: big programs: helpers (gfind, GMR...) stay calls, or the driver expands them at each access for minutes
        for (size_t w_ = 5; w_ < n;) { uint32_t wc_ = spv[w_] >> 16; if (!wc_) break; if ((spv[w_] & 0xFFFF) == 54 && wc_ == 5) spv[w_ + 3] |= 2; /* OpFunction: DontInline */ w_ += wc_; }
    }
    cp->p.nbinds = vk_reflect(spv, n, cp->p.binds, MAX_BIND);
    if (cp->ryu) {
        // The fallback translator accesses storage slots through individual descriptor bindings.
        for (int i = 0; i < cp->p.nbinds; i++) {
            const VkBindingInfo *binding = &cp->p.binds[i];
            if (binding->type == VK_DESCRIPTOR_TYPE_STORAGE_BUFFER &&
                binding->binding >= RYU_SBUF_BINDING && binding->binding < RYU_SBUF_BINDING + 16)
                cp->ryu_storage_slots |= 1u << (binding->binding - RYU_SBUF_BINDING);
        }
    }
    VkShaderModule m = vk_module(spv, n);
    free(spv);
    if (!m) {
        LOG("[compute] cs %llx: shader module creation failed\n", (unsigned long long)cp->code);
        atomic_store(&cp->p.state, 2);
        build_end(bs);
        return;
    }
    if (!cp->ryu) mark_dynamic_cs(&cp->p);
    cp->p.layout = make_layout(&cp->p, 1, VK_SHADER_STAGE_COMPUTE_BIT, 0);
    VkSpecializationMapEntry me[3] = {{0, 0, 4}, {1, 4, 4}, {2, 8, 4}};
    VkSpecializationInfo spec = {3, me, 12, cp->local};
    VkComputePipelineCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
                                      .stage = {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
                                                .stage = VK_SHADER_STAGE_COMPUTE_BIT, .module = m, .pName = "main",
                                                .pSpecializationInfo = &spec},
                                      .layout = cp->p.layout};
    // SwitchRecomp: MUA3 has compute shaders of 12000+ instructions whose translation the NVIDIA driver optimizes for
    // many minutes, and until then their dispatches are skipped. Those are built without its optimizer.
    { size_t len_ = cp->si->msl ? strlen(cp->si->msl) : 0; LOG("[compute] cs %llx: %zu KB of GLSL\n", (unsigned long long)cp->code, len_ >> 10);
      if (!cp->ryu && len_ > 150000 && !getenv("SWR_LAS_OPT_BIG_CS")) ci.flags |= VK_PIPELINE_CREATE_DISABLE_OPTIMIZATION_BIT; }
    SLOW_FEEDBACK(ci);
    VkResult r = vkCreateComputePipelines(g_vk.dev, g_vk.pcache, 1, &ci, NULL, &cp->pipe);
    SLOW_FEEDBACK_HIT();
    atomic_fetch_add(&stat_compiles, 1);
    atomic_store(&cp->p.state, r == VK_SUCCESS ? 1 : 2);
    build_end(bs);
    if (r != VK_SUCCESS) LOG("[compute] cs %llx: pipeline failed: %d\n", (unsigned long long)cp->code, r);
    slow_build(t0, "pipeline cs", cp->code, 0);
}

// Compute programs by code address. SwitchRecomp: grows. It was a fixed 256: once full, every new program was never
// stored, so it was rebuilt on each use and its dispatches skipped while building - in MUA3's pause menu the characters
// flickered every few seconds (cs 5f0b5ab6e87d8995 "building" over and over, 8-16 compiles per 2 s).
static struct CsEnt { uint64_t addr; CsProg *cp; ShaderKey key; } *g_cs_tab;
static int g_cs_cap;
static void cs_tab_add(uint64_t addr, const ShaderKey *k, CsProg *cp) {
    if (g_cs_n == g_cs_cap) {
        int cap = g_cs_cap ? g_cs_cap * 2 : 256;
        struct CsEnt *t = realloc(g_cs_tab, (size_t)cap * sizeof *t);
        if (!t) return;   // (out of memory: not stored, as before)
        g_cs_tab = t; g_cs_cap = cap;
        if (cap > 256) LOG("[compute] program table grown to %d entries\n", cap);
    }
    g_cs_tab[g_cs_n].addr = addr; g_cs_tab[g_cs_n].key = *k; g_cs_tab[g_cs_n].cp = cp; g_cs_n++;
}

static uint64_t cs_content_key(uint64_t code_hash, const uint32_t local[3]) {
    uint64_t h = code_hash;
    for (int i = 0; i < 3; i++) { h ^= local[i]; h *= 0x100000001B3ull; }
    return h;
}

static bool translate_compute(CsProg *cp, const uint8_t *code, size_t max, uint32_t c1_size, uint64_t addr) {
    maxwell_gmem_base = HEAP_BASE;
    maxwell_gmem_size = HEAP_MAX;
    maxwell_gmem_chunk_shift = gmem_chunk_shift();
    ShaderKey k = cp->key;
    k.glsl = 1;
    {   // SwitchRecomp: SWR_LAS_DUMP_CS=<dir> writes each compute program's raw Maxwell code, for trying other translators
        const char *dd = getenv("SWR_LAS_DUMP_CS");
        if (dd) {
            char pth[512]; snprintf(pth, sizeof pth, "%s/cs_%llx.bin", dd, (unsigned long long)addr);
            FILE *df = fopen(pth, "wb");
            if (df) { fwrite(code, 1, max < (1u << 20) ? max : (1u << 20), df); fclose(df); }
            LOG("[compute] dumped cs %llx: max %zu, local %u %u %u\n", (unsigned long long)addr, max, cp->local[0], cp->local[1], cp->local[2]);
        }
    }
    pthread_mutex_lock(&translate_lock);
    cp->si = maxwell_translate(code, max, STAGE_COMPUTE, &k);
    pthread_mutex_unlock(&translate_lock);
    cp->p.vi = cp->si;
    if (!cp->si->msl) {
        LOG("[compute] translate failed: %s (code %llx)\n", cp->si->error, (unsigned long long)addr);
        atomic_store(&cp->p.state, 2);
        return false;
    }
    bt_note_hash(cp->hash, cp->si->bt_used);
    bt_note_addr(addr, cp->si->bt_used);
    if (strlen(cp->si->msl) > RYU_GLSL_LIMIT || ryu_forced(cp->hash)) {  // (for ryu_compute, on a worker: the guest's copy may change by then)
        cp->rcode_n = max, cp->rc1_n = c1_size;
        cp->rcode = malloc(max + c1_size);
        memcpy(cp->rcode, code, max + c1_size);
    }
    return true;
}

static void cs_translate_job(void *arg) {
    CsProg *cp = arg;
    if (!translate_compute(cp, cp->tcode, cp->tmax, cp->tc1, cp->code)) return;
    save_glsl(cp->si->msl, cp->code, "cs");
    run_job(build_compute, cp);
}

static CsProg *compute_program(NvnProgram *np) {
    NvnShaderStage *ss = &np->stages[5];
    if (!ss->code_addr) return NULL;
    ShaderKey k={0};k.glsl=1;buffer_texture_key(&k,5,ss);
    struct CsEnt *tab = g_cs_tab;
    int n = g_cs_n;
    // (a fight frame makes ~330 dispatches, each scanning the whole table from the start: the last hit per address
    // first. An index past the table's end - after vk_exec_reset - is never used.)
    static int hint[1024];
    unsigned hs = (unsigned)((ss->code_addr >> 4) ^ (ss->code_addr >> 14)) & 1023u;
    int hi = hint[hs] - 1;
    if (hi >= 0 && hi < n && tab[hi].addr == ss->code_addr && !memcmp(&tab[hi].key, &k, sizeof k)) {
        shader_fp_check(&tab[hi].cp->p.fp[0], ss, "cs");
        return tab[hi].cp;
    }
    for (int i = 0; i < n; i++)
        if (tab[i].addr == ss->code_addr && !memcmp(&tab[i].key,&k,sizeof k)) {
            hint[hs] = i + 1;
            shader_fp_check(&tab[i].cp->p.fp[0], ss, "cs");  // (keyed by code address: shader_prep.h)
            return tab[i].cp;
        }
    uint32_t local[3];
    for (int i = 0; i < 3; i++) {
        local[i] = ss->control ? *(const uint32_t *)(ss->control + 0x748 + 4 * i) : 1;
        if (!local[i]) local[i] = 1;
    }
    if (shader_rec_recording() && shader_stage_hash(ss)) {
        extern void swr_prep_blob(const NvnShaderStage *s);
        ShaderRec rec = {.kind = 'C', .vs = shader_stage_hash(ss), .local = {local[0], local[1], local[2]}, .bt = {{k.buffer_targets, k.buffer_uint, k.buffer_sint}}};
        swr_prep_blob(ss);
        shader_rec_note(&rec);
    }
    uint64_t ch = shader_stage_hash(ss);
    uint32_t kbt[3] = {k.buffer_targets, k.buffer_uint, k.buffer_sint};
    CsProg *cp = ch && prep_cs_n ?  PREP_GET(prep_cs, cs_content_key(hash_words(ch, kbt, sizeof kbt), local)) : NULL;  // prepared before the game
    {   // (profiling: the cache name of each compute shader the [gpuprof] lines name by code address)
        static int on = -1;
        if (on < 0) on = getenv("LARECOMP_VK_PROF") != NULL;
        if (on) LOG("[cs-id] code %llx hash %016llx local %ux%ux%u%s\n", (unsigned long long)ss->code_addr, (unsigned long long)ch,
                    local[0], local[1], local[2], cp ? " (prepared)" : "");
    }
    if (cp) {
        cs_tab_add(ss->code_addr, &k, cp);
        shader_fp_check(&cp->p.fp[0], ss, "cs");
        return cp;
    }
    shader_first_visit("compute", ch, 0, cs_content_key(ch, local));
    cp = calloc(1, sizeof *cp);cp->key=k;cp->hash=ch;
    shader_fp_check(&cp->p.fp[0], ss, "cs");  // (takes the fingerprint)
    cp->code = ss->code_addr;  // (for the build logs)
    cs_tab_add(ss->code_addr, &k, cp);
    memcpy(cp->local, local, sizeof local);
    // SwitchRecomp: translated on the translator thread, as graphics programs are: generating up to 1.3 MB of GLSL here
    // stalled the render thread. Its dispatches are skipped until the build is done, as during the build itself.
    cp->tcode = (const uint8_t *)swr_las_pointer(ss->code_addr);
    cp->tmax = ss->const_offset ? ss->const_offset : 0x10000;
    cp->tc1 = ss->const_offset ? ss->const_size : 0;
    run_translate(cs_translate_job, cp);
    return cp;
}

// ================================================================== shader preparation (shader_prep.h)
// Each record: translated here (one thread, the translator isn't re-entrant), compiled and built on the worker
// threads (run_job), kept in the prep_* tables for the game.
typedef struct { void (*fn)(void *); void *arg; } PrepJob;
static void prep_job_run(void *a) {
    PrepJob *j = a;
    j->fn(j->arg);
    free(j);
    prep_pending--;
}
static void prep_job(void (*fn)(void *), void *arg) {
    PrepJob *j = malloc(sizeof *j);
    j->fn = fn, j->arg = arg;
    prep_pending++;
    run_prep_job(prep_job_run, j);
}

static _Atomic int prep_pipe_dups;  // records whose pipeline another record already made
bool renderer_prepare_begin(void) { return g_vk.dev != VK_NULL_HANDLE; }
int renderer_prepare_pending(void) { return prep_pending; }
static void gpl_probe(void);
static void gpl_probe_note(Pipe *pp);
void renderer_prepare_end(void) {
    vk_pipeline_cache_save();  // (otherwise only kept at exit)
    static bool logged;        // (the counts: once per process, the background preparation runs once)
    if (!logged) {
        logged = true;
        pthread_mutex_lock(&prep_lock);
        size_t n = prep_pipes_n;
        pthread_mutex_unlock(&prep_lock);
        LOG("[vk] prepared %zu pipelines (%d records shared one, vertex input %s)\n", n, atomic_load(&prep_pipe_dups),
            g_vk.vids ? "dynamic" : "in each pipeline");
        if (g_vk.gpl_probe) gpl_probe();
    }
}

typedef struct { Pipe *pp; ShaderRec r; } PrepPipe;
static void prep_pipeline(void *arg) {
    PrepPipe *a = arg;
    Prog *pr = a->pp->k.prog;
    // its program's compile was queued before (the queue is first in, first out): wait for it to finish
    while (atomic_load(&pr->state) == 0) { struct timespec ts = {0, 1000000}; nanosleep(&ts, NULL); }
    if (atomic_load(&pr->state) != 1) { atomic_store(&a->pp->state, 2); free(a); return; }
    const ShaderRec *r = &a->r;
    // the pass's attachment formats as begin_pass makes them for these targets
    VkFormat color[8] = {0}, depth = VK_FORMAT_UNDEFINED, stencil = VK_FORMAT_UNDEFINED;
    uint32_t ncolor = r->ncolor;
    for (uint32_t i = 0; i < ncolor && i < 8; i++) {
        if (!r->color[i]) continue;
        VkFormat b = vk_image_format(r->color[i], NULL);
        color[i] = r->cview[i] && vk_format(r->color[i]) == b ? vk_format(r->cview[i]) : b;
    }
    while (ncolor && !r->color[ncolor - 1]) ncolor--;
    if (r->depth && renderer_format_is_depth(r->depth)) {
        VkImageAspectFlags asp;
        VkFormat b = vk_image_format(r->depth, &asp);
        if (asp & VK_IMAGE_ASPECT_DEPTH_BIT) depth = b;
        if (asp & VK_IMAGE_ASPECT_STENCIL_BIT) stencil = b;
    }
    const PipeIn in = {r->attrib, r->nattrib, r->stream, r->nstream, r->color, r->channel_mask, r->blend_on, r->blend,
                       r->a2c, r->topo, r->poly_fill};
    pipe_key_fill(&a->pp->k, pr, &in, color, ncolor, depth, stencil, r->samples ? r->samples : 1, NULL);
    uint64_t ph = hash_words(0xcbf29ce484222325ull, &a->pp->k, sizeof a->pp->k);
    if (!ph) ph = 1;
    // Another record makes the same pipeline (with dynamic vertex input: every record differing only in its vertex
    // layout): built once. Claimed before the build, so records on other worker threads at the same time see it too
    // (the game skips a draw whose prepared pipeline is still building or failed, as with one it builds itself).
    pthread_mutex_lock(&prep_lock);
    bool dup = prep_get(prep_pipes, prep_pipes_cap, ph) != NULL;
    if (!dup) prep_put(&prep_pipes, &prep_pipes_cap, &prep_pipes_n, ph, a->pp);
    pthread_mutex_unlock(&prep_lock);
    if (dup) { atomic_fetch_add(&prep_pipe_dups, 1); free(a->pp); free(a); return; }
    build_pipeline(a->pp);
    gpl_warm(&a->pp->k);  // (its shader parts, for pipelines of the same shaders first met in play)
    if (g_vk.gpl_probe) gpl_probe_note(a->pp);
    free(a);
}

// (FUA3.exe --prepare-shaders, a pair of shaders found in the game files: record kind 'L') the program's two shader
// libraries with the usual state (filled polygons, single-sampled, no alpha to coverage) into the driver's cache: a
// pipeline first met in play then finds them, whatever its other state, and links in ~1 ms
static void prep_libs(void *arg) {
    Prog *pr = arg;
    while (atomic_load(&pr->state) == 0) { struct timespec ts = {0, 1000000}; nanosleep(&ts, NULL); }
    if (atomic_load(&pr->state) != 1) return;
    PipeKey k;
    memset(&k, 0, sizeof k);
    k.prog = pr, k.poly_fill = 1, k.samples = 1, k.topo_class = 2;
    gpl_warm(&k);
}

bool renderer_prepare(const ShaderRec *r, const ShaderBlob *vsb, const ShaderBlob *fsb) {
    // SwitchRecomp: the game's own translations first (they share translate_lock with this one): wait while any is queued
    for (int i = 0; i < 500 && tjobs_head; i++) { struct timespec ts = {0, 2000000}; nanosleep(&ts, NULL); }
    if (r->kind == 'C') {
        uint64_t ck = cs_content_key(hash_words(r->vs, r->bt[0], sizeof r->bt[0]), r->local);
        if (PREP_GET(prep_cs, ck)) return true;
        CsProg *cp = calloc(1, sizeof *cp);
        cp->key.glsl = 1; cp->key.buffer_targets = r->bt[0][0]; cp->key.buffer_uint = r->bt[0][1]; cp->key.buffer_sint = r->bt[0][2];
        cp->code = r->vs;  // (prepared: its content hash, for the build logs)
        cp->hash = r->vs;
        memcpy(cp->local, r->local, sizeof cp->local);
        if (!translate_compute(cp, vsb->code, vsb->const_offset ? vsb->const_offset : 0x10000, vsb->const_offset ? vsb->const_size : 0, 0)) return false;
        PREP_PUT(prep_cs, ck, cp);
        prep_job(build_compute, cp);
        return true;
    }
    // the keys the draw path makes for this state (draw_)
    ShaderKey vkey = {0}, fkey = {0};
    vkey.glsl = fkey.glsl = 1;
    vkey.flip_y = fkey.flip_y = (r->flags & SR_FLIP_Y) != 0;
    vkey.depth_minus_one = (r->flags & SR_DEPTH_MINUS_ONE) != 0;
    vkey.flip_x = fkey.flip_x = (r->flags & SR_FLIP_X) != 0;
    for (int i = 0; i < r->nattrib; i++) vkey.attr_kind[i] = (uint8_t)attr_kind(r->attrib[i] & 0xFF);
    for (int i = 0; i < r->ncolor && i < 8; i++) if (r->color[i]) fkey.rt_kind[i] = (uint8_t)rt_kind(r->color[i]);
    vkey.buffer_targets = r->bt[0][0]; vkey.buffer_uint = r->bt[0][1]; vkey.buffer_sint = r->bt[0][2];
    fkey.buffer_targets = r->bt[1][0]; fkey.buffer_uint = r->bt[1][1]; fkey.buffer_sint = r->bt[1][2];
    uint64_t ck = prog_content_key(prep_vs_id(r->vs, r->gs), r->fs, &vkey, &fkey);
    Prog *p = PREP_GET(prep_progs, ck);
    if (!p) {
        p = calloc(1, sizeof *p);
        p->code_is_host = true;
        p->code[0] = (uintptr_t)vsb->code;
        p->code[1] = (uintptr_t)fsb->code;
        p->cmax[0] = vsb->const_offset ? vsb->const_offset : 0x10000;
        p->cmax[1] = fsb->const_offset ? fsb->const_offset : 0x10000;
        p->vkey = vkey;
        p->fkey = fkey;
        p->prep_vh = r->vs, p->prep_fh = r->fs;
        if (r->gs) {
            extern const ShaderBlob *swr_prep_gs_blob;
            if (!swr_prep_gs_blob) { free(p); return false; }
            prog_set_gs(p, r->gs, swr_prep_gs_blob->code, swr_prep_gs_blob->const_offset ? swr_prep_gs_blob->const_offset : swr_prep_gs_blob->size);
        }
        bool ok = translate_program_now(p);
        p->code[0] = p->code[1] = 0;  // (the game files' copies are gone after this call)
        PREP_PUT(prep_progs, ck, p);  // (failed ones too: the game then skips them as it would its own)
        if (!ok) return false;
        prep_job(compile_program, p);
    }
    if (atomic_load(&p->state) == 2) return false;
    if (r->kind == 'L') {  // (a shader pair found in the game files: only its shader libraries, no pipeline)
        if (g_vk.gpl) prep_job(prep_libs, p);
        return true;
    }
    PrepPipe *a = calloc(1, sizeof *a);
    a->pp = calloc(1, sizeof *a->pp);
    a->pp->k.prog = p;
    a->r = *r;
    prep_job(prep_pipeline, a);
    return true;
}

// ================================================================== graphics pipeline library probe (measurement only)
// LARECOMP_VK_GPL_PROBE=1 (or =<N>): after shader preparation, the first N prepared pipelines (20; in the order the
// list's records built them) are built again three ways and timed, on the preparing thread, one at a time:
//   full:      one vkCreateGraphicsPipelines, as the game builds them;
//   libraries: the four VK_EXT_graphics_pipeline_library parts (vertex input, pre-rasterization with the vertex shader,
//              fragment shader, fragment output) plus a fast link (no link-time optimization);
//   optimized: the same parts linked again with link-time optimization (what would replace a fast-linked pipeline).
// Every build is cold: no pipeline cache, and a specialization constant no shader reads (a new value per build and
// run) makes each one new to the driver's own caches. The results are destroyed; only [gpl] log lines remain.
// Nothing else uses the extension: the device enables it only with this variable set (device.c).
#ifdef VK_EXT_graphics_pipeline_library
#define GPL_PROBE_MAX 256
static Pipe *gpl_sample[GPL_PROBE_MAX];
static int gpl_nsample;
static void gpl_probe_note(Pipe *pp) {
    if (atomic_load(&pp->state) != 1) return;
    pthread_mutex_lock(&prep_lock);
    if (gpl_nsample < GPL_PROBE_MAX) gpl_sample[gpl_nsample++] = pp;
    pthread_mutex_unlock(&prep_lock);
}

static double gpl_ms_since(uint64_t t0) { return (double)(SDL_GetTicksNS() - t0) / 1e6; }

// One pipeline: [0] full, [1] vertex input, [2] pre-rasterization, [3] fragment shader, [4] fragment output, [5] fast
// link, [6] optimized link (ms). false: a build failed (logged).
static bool gpl_probe_one(const PipeKey *k, uint32_t nonce, double t[7]) {
    PipeCI c;
    pipe_ci_fill(&c, k);
    VkSpecializationMapEntry me = {0x7fff, 0, 4};  // (no shader declares this id: it only makes the build unique)
    VkSpecializationInfo spec = {1, &me, 4, &nonce};
    c.stages[0].pSpecializationInfo = c.stages[1].pSpecializationInfo = &spec;
    VkPipeline full = VK_NULL_HANDLE, lib[4] = {0}, fast = VK_NULL_HANDLE, opt = VK_NULL_HANDLE;
    const char *fail = NULL;
    VkResult r;
    uint64_t t0 = SDL_GetTicksNS();
    r = vkCreateGraphicsPipelines(g_vk.dev, VK_NULL_HANDLE, 1, &c.pi, NULL, &full);
    t[0] = gpl_ms_since(t0);
    if (r != VK_SUCCESS) { fail = "full"; goto out; }
    nonce ^= 0x80000000u;  // (the libraries: new to the caches too, not the full pipeline's shaders again)
    static const VkGraphicsPipelineLibraryFlagsEXT part[4] = {
        VK_GRAPHICS_PIPELINE_LIBRARY_VERTEX_INPUT_INTERFACE_BIT_EXT, VK_GRAPHICS_PIPELINE_LIBRARY_PRE_RASTERIZATION_SHADERS_BIT_EXT,
        VK_GRAPHICS_PIPELINE_LIBRARY_FRAGMENT_SHADER_BIT_EXT, VK_GRAPHICS_PIPELINE_LIBRARY_FRAGMENT_OUTPUT_INTERFACE_BIT_EXT};
    static const char *part_name[4] = {"vertex input", "pre-rasterization", "fragment shader", "fragment output"};
    for (int i = 0; i < 4; i++) {
        VkGraphicsPipelineLibraryCreateInfoEXT li = {.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_LIBRARY_CREATE_INFO_EXT,
                                                     .pNext = &c.ri, .flags = part[i]};
        VkGraphicsPipelineCreateInfo pi = {.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, .pNext = &li,
            .flags = VK_PIPELINE_CREATE_LIBRARY_BIT_KHR | VK_PIPELINE_CREATE_RETAIN_LINK_TIME_OPTIMIZATION_INFO_BIT_EXT,
            .pDynamicState = &c.dy, .layout = c.pi.layout};
        switch (i) {
        case 0: pi.pVertexInputState = c.pi.pVertexInputState; pi.pInputAssemblyState = &c.ia; break;
        case 1: pi.stageCount = 1; pi.pStages = &c.stages[0]; pi.pViewportState = &c.vs; pi.pRasterizationState = &c.rs; break;
        case 2: pi.stageCount = 1; pi.pStages = &c.stages[1]; pi.pDepthStencilState = &c.ds; pi.pMultisampleState = &c.ms; break;
        case 3: pi.pColorBlendState = &c.cb; pi.pMultisampleState = &c.ms; break;
        }
        t0 = SDL_GetTicksNS();
        r = vkCreateGraphicsPipelines(g_vk.dev, VK_NULL_HANDLE, 1, &pi, NULL, &lib[i]);
        t[1 + i] = gpl_ms_since(t0);
        if (r != VK_SUCCESS) { fail = part_name[i]; goto out; }
    }
    for (int o = 0; o < 2; o++) {
        VkPipelineLibraryCreateInfoKHR li = {.sType = VK_STRUCTURE_TYPE_PIPELINE_LIBRARY_CREATE_INFO_KHR, .libraryCount = 4,
                                             .pLibraries = lib};
        VkGraphicsPipelineCreateInfo pi = {.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, .pNext = &li,
            .flags = o ? VK_PIPELINE_CREATE_LINK_TIME_OPTIMIZATION_BIT_EXT : 0, .layout = c.pi.layout};
        t0 = SDL_GetTicksNS();
        r = vkCreateGraphicsPipelines(g_vk.dev, VK_NULL_HANDLE, 1, &pi, NULL, o ? &opt : &fast);
        t[5 + o] = gpl_ms_since(t0);
        if (r != VK_SUCCESS) { fail = o ? "optimized link" : "fast link"; goto out; }
    }
out:
    if (fail) LOG("[gpl] probe: %s build failed (%d)\n", fail, r);
    VkPipeline all[7] = {full, lib[0], lib[1], lib[2], lib[3], fast, opt};
    for (int i = 0; i < 7; i++) if (all[i]) vkDestroyPipeline(g_vk.dev, all[i], NULL);
    return !fail;
}

static void gpl_probe(void) {
    const char *e = getenv("LARECOMP_VK_GPL_PROBE");
    int want = e && atoi(e) > 1 ? atoi(e) : 20;
    if (want > GPL_PROBE_MAX) want = GPL_PROBE_MAX;
    pthread_mutex_lock(&prep_lock);
    int n = gpl_nsample < want ? gpl_nsample : want;
    pthread_mutex_unlock(&prep_lock);
    if (!n) { LOG("[gpl] probe: no prepared pipelines to measure\n"); return; }
    LOG("[gpl] probe: building %d prepared pipelines three ways (cold, one at a time; vertex input %s)\n", n,
        g_vk.vids ? "dynamic" : "in each pipeline");
    double sum[7] = {0}, mx[7] = {0};
    int ok = 0;
    uint32_t nonce = (uint32_t)SDL_GetTicksNS() & 0x7fffffffu;
    uint64_t t0 = SDL_GetTicksNS();
    for (int i = 0; i < n; i++) {
        const PipeKey *k = &gpl_sample[i]->k;
        double t[7] = {0};
        if (!gpl_probe_one(k, nonce + (uint32_t)i, t)) continue;
        ok++;
        for (int j = 0; j < 7; j++) { sum[j] += t[j]; if (t[j] > mx[j]) mx[j] = t[j]; }
        LOG("[gpl] %2d vs/fs %016llx %016llx: full %.1f ms; libraries %.1f + %.1f + %.1f + %.1f ms, fast link %.2f ms; "
            "optimized link %.1f ms\n", i, (unsigned long long)k->prog->prep_vh, (unsigned long long)k->prog->prep_fh,
            t[0], t[1], t[2], t[3], t[4], t[5], t[6]);
    }
    if (!ok) { LOG("[gpl] probe: every build failed\n"); return; }
    double libs = sum[1] + sum[2] + sum[3] + sum[4];
    LOG("[gpl] probe summary, %d pipelines (%.0f ms in all): full %.0f ms (avg %.1f, max %.1f); "
        "libraries %.0f ms (vertex input %.1f, pre-rasterization %.0f, fragment shader %.0f, fragment output %.1f) "
        "+ fast link %.1f ms (avg %.2f, max %.2f); optimized link %.0f ms (avg %.1f, max %.1f)\n",
        ok, gpl_ms_since(t0), sum[0], sum[0] / ok, mx[0], libs, sum[1], sum[2], sum[3], sum[4], sum[5], sum[5] / ok, mx[5],
        sum[6], sum[6] / ok, mx[6]);
}
#else
static void gpl_probe_note(Pipe *pp) { (void)pp; }
static void gpl_probe(void) {}
#endif

// SwitchRecomp: with LARECOMP_VK_RECORDER_WAIT_PIPES=1 a program still translating or compiling is waited for here
// instead of its draw or dispatch being skipped, so one-shot effects (the pause backdrop) keep their first draw as
// with LARECOMP_SYNC_SHADERS, while the builds themselves stay on the worker threads (in parallel, and pipelines
// are waited for by the recorder thread, not here). The waits share a budget per frame the renderer executes
// (LARECOMP_BUILD_WAIT_MS, default 10): program builds take up to ~140 ms each and are met one after another, so
// waiting for all of them froze the game as long as LARECOMP_SYNC_SHADERS did; past the budget the draw is skipped
// and the build finishes in the background. Logs how many waits ran out (each: a draw that missed its first frame).
static void wait_built_in(_Atomic int *state, void *job_arg);
static void wait_built(_Atomic int *state, void *job_arg) {
    if (atomic_load(state) != 0) return;
    uint64_t t = SDL_GetTicksNS();
    wait_built_in(state, job_arg);
    cum_build_ns += SDL_GetTicksNS() - t;
}
static void wait_built_in(_Atomic int *state, void *job_arg) {
    if (atomic_load(state) != 0 || !rec_wait_pipes()) return;
    if (build_budgeted()) promote_build(job_arg);  // (front of its queue; the budget below bounds the wait)
    else while (atomic_load(state) == 0 && steal_build(job_arg)) {}  // its translate and compile, if still queued
    if (atomic_load(state) != 0) return;
    static int64_t budget = -1;
    static uint64_t win_frame = ~0ull, used, timeouts, last_log;
    if (budget < 0) budget = (int64_t)(getenv("LARECOMP_BUILD_WAIT_MS") ? atof(getenv("LARECOMP_BUILD_WAIT_MS")) : 1000.0) * 1000000;
    extern uint64_t renderer_exec_frame(void);
    uint64_t t0 = SDL_GetTicksNS(), fr = renderer_exec_frame();
    if (fr != win_frame) { win_frame = fr; used = 0; }
    uint64_t now = t0;
    while (atomic_load(state) == 0 && used + (now - t0) < (uint64_t)budget) {
        struct timespec ts = {0, 200000}; nanosleep(&ts, NULL);
        now = SDL_GetTicksNS();
    }
    used += now - t0;
    if (atomic_load(state) == 0) {
        timeouts++;
        if (now - last_log > 2000000000ull) { last_log = now; LOG("[vk] build waits past the %.0f ms budget so far: %llu\n", budget / 1e6, (unsigned long long)timeouts); }
    }
}

// SwitchRecomp: compute overlap within a resident run. A heavy fight frame makes ~330 dispatches, most of them 1-5
// workgroups, each behind a compute -> compute barrier: the GPU ran one tiny dispatch at a time (~4 ms of a 4K frame
// mostly idle). A run's dispatches reach memory only through their bound storage ranges (gfast), so a dispatch that
// reads no range written since the last barrier, and writes none read or written since, needs no barrier: they run
// side by side. Storage images (or anything else unknown) keep the barrier. SWR_LAS_CS_OVERLAP=0: a barrier each time.
#define OV_MAX 96
static struct { uint64_t lo, hi; } ov_r[OV_MAX], ov_w[OV_MAX];
static int ov_nr, ov_nw;
static bool ov_img;
static bool cs_overlap_on(void) {
    static int v = -1;
    if (v < 0) { const char *e = getenv("SWR_LAS_CS_OVERLAP"); v = !e || atoi(e) != 0; LOG("[vk] compute overlap %s\n", v ? "on" : "off (SWR_LAS_CS_OVERLAP=0)"); }
    return v;
}
static void ov_reset(void) { ov_nr = ov_nw = 0; ov_img = false; }
static bool ov_hit(uint64_t lo, uint64_t hi, const void *tab, int n) {
    const struct { uint64_t lo, hi; } *t = tab;
    for (int i = 0; i < n; i++) if (lo < t[i].hi && t[i].lo < hi) return true;
    return false;
}

static void dispatch_compute_body(uint32_t gx, uint32_t gy, uint32_t gz);
static void dispatch_compute(uint32_t gx, uint32_t gy, uint32_t gz) {  // (VK_PROF: its CPU time)
    uint64_t t0 = prof ? SDL_GetTicksNS() : 0;
    dispatch_compute_body(gx, gy, gz);
    if (prof) prof_disp += SDL_GetTicksNS() - t0;
}
static void dispatch_compute_body(uint32_t gx, uint32_t gy, uint32_t gz) {
    uint64_t q0 = prof ? SDL_GetTicksNS() : 0;
    snap_reason = "compute"; snapshots_invalidate(NULL);
    if (!st.program || !gx || !gy || !gz) return;
    CsProg *cp = compute_program(st.program);
    if (prof) { uint64_t q1 = SDL_GetTicksNS(); prof_disp_prog += q1 - q0; q0 = q1; }
    if (cp) wait_built(&cp->p.state, cp);
    if (!cp || atomic_load(&cp->p.state) != 1) { SKIP_CS(!cp ? SK_NO_STAGES : atomic_load(&cp->p.state) == 2 ? SK_CS_FAILED : SK_CS_BUILDING); return; }
    {   // LARECOMP_SKIP_CS=<code address hex> (debug): skip that compute shader's dispatches, to see what it does
        static uint64_t skip = ~0ull;
        if (skip == ~0ull) { const char *e = getenv("LARECOMP_SKIP_CS"); skip = e ? strtoull(e, NULL, 16) : 0; }
        if (skip && st.program->stages[5].code_addr == skip) { SKIP_CS(SK_DEBUG_SKIP); return; }
        {   // SWR_LAS_SKIP_CS=all or <hex>,<hex>
            static uint64_t sk[32]; static int nsk = -1, all;
            if (nsk < 0) { nsk = 0; const char *p = getenv("SWR_LAS_SKIP_CS"); if (p && !strcmp(p, "all")) all = 1; else for (; p && *p && nsk < 32;) { sk[nsk++] = strtoull(p, (char **)&p, 16); while (*p == 0x2c) p++; } }
            if (all) { SKIP_CS(SK_DEBUG_SKIP); return; }
            for (int i = 0; i < nsk; i++) if (sk[i] == st.program->stages[5].code_addr) { SKIP_CS(SK_DEBUG_SKIP); return; }
        }
    }
    if (cp->si->uses_gmem && getenv("LARECOMP_LOG_CS_SBUF")) {  // (debug) the storage buffers bound to gmem dispatches
        // (=<hex address> above 1: only dispatches binding it, with the program's hash)
        static uint64_t seen_cs[16];
        static int seen_n[16];
        uint64_t only = strtoull(getenv("LARECOMP_LOG_CS_SBUF"), NULL, 16);
        bool want = only < 2;
        for (int i = 0; i < 16 && !want; i++) want = st.sbuf[5][i].addr <= only && only < st.sbuf[5][i].addr + st.sbuf[5][i].size;
        int k = 0;
        while (k < 15 && seen_cs[k] && seen_cs[k] != st.program->stages[5].code_addr) k++;
        if (want) seen_cs[k] = st.program->stages[5].code_addr;
        if (want && seen_n[k]++ < 24) {
            LOG("[cs] %llx %016llx %ux%ux%u:", (unsigned long long)st.program->stages[5].code_addr, (unsigned long long)cp->hash, gx, gy, gz);
            for (int i = 0; i < 16; i++)
                if (st.sbuf[5][i].addr) LOG(" sb%d %llx+%llx", i, (unsigned long long)st.sbuf[5][i].addr, (unsigned long long)st.sbuf[5][i].size);
            LOG("\n");
        }
    }
    st_cs_stores = cp->si->uses_gmem_store;
    if (prof) q0 = SDL_GetTicksNS();
    snap_apply(5, 0xFFFF);  // (overlap) every bound slot: the probe / copy decision per range, before gfast and the sets read the table
    if (prof) { uint64_t q1 = SDL_GetTicksNS(); prof_disp_snap += q1 - q0; q0 = q1; }
    vk_end_pass();
    bool gfast = cp->si->uses_gmem_map || cp->ryu, res = gfast && gres_on();
    gres_hold = res;  // (a resident run goes on through this dispatch; anything else ends it in vk_cmd)
    VkCommandBuffer cb = vk_cmd();
    // (compute overlap) this dispatch's bound storage ranges, and whether it may store
    uint16_t ov_slots = cp->ryu ? cp->ryu_storage_slots : UINT16_MAX;
    uint64_t dlo[16], dhi[16];
    int dn = 0;
    for (int i = 0; i < 16; i++) {
        if (!(ov_slots & (1u << i))) continue;
        uint64_t a = sbufs(5)[i].addr, sz = sbufs(5)[i].size;
        if (a && sz) { dlo[dn] = a; dhi[dn] = a + sz; dn++; }
    }
    bool ov_stores = cp->si->uses_gmem_store || cp->ryu, ov_imgs = cp->si->nimg > 0;
    if (res && gres_ne) {  // (the previous command was a gfast dispatch of this run: compute -> compute (and its copies in))
        bool need = !cs_overlap_on() || ov_img || ov_imgs || !dn || ov_nr + dn > OV_MAX || ov_nw + dn > OV_MAX;
        for (int i = 0; i < dn && !need; i++)
            if (ov_hit(dlo[i], dhi[i], ov_w, ov_nw) || (ov_stores && ov_hit(dlo[i], dhi[i], ov_r, ov_nr))) need = true;
        if (need) {
            gfast_barrier(cb, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_MEMORY_WRITE_BIT,
                          VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_2_COPY_BIT,
                          VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT);
            ov_reset();
            stat_cs_barrier++;
        } else stat_cs_overlap++;
    } else { vk_full_barrier(cb); ov_reset(); }
    for (int i = 0; i < dn && ov_nr < OV_MAX; i++) {
        ov_r[ov_nr].lo = dlo[i], ov_r[ov_nr].hi = dhi[i], ov_nr++;
        if (ov_stores && ov_nw < OV_MAX) ov_w[ov_nw].lo = dlo[i], ov_w[ov_nw].hi = dhi[i], ov_nw++;
    }
    if (ov_imgs) ov_img = true;
    gp_mark(cb, "dispatch %ux%ux%u (local %ux%ux%u) cs %llx gmem %d", gx, gy, gz, cp->local[0], cp->local[1], cp->local[2],
            (unsigned long long)st.program->stages[5].code_addr, cp->si->uses_gmem);
    dl_note("dispatch %ux%ux%u cs %llx gmem %d", gx, gy, gz, (unsigned long long)st.program->stages[5].code_addr, cp->si->uses_gmem);
    nfeedback = 0;
    if (ct_on()) {
        LOG("[ct] dispatch cs %llx %ux%ux%u | tex", (unsigned long long)st.program->stages[5].code_addr, gx, gy, gz);
        for (int i = 0; i < cp->si->ntex; i++) {
            NvnTexture *t = shader_texture_object(5, &cp->si->tex[i]);
            if (t) LOG(" %s%p/%#x", cp->si->tex[i].is_image ? "I:" : "", (void *)t, t->format);
        }
        LOG("\n");
    }
    if (cp->ryu) {  // (its stores leave no report, so the snapshots must take every slot as written)
        csw_note(st.program->stages[5].code_addr, 0, 0xFFFF);
    }
    if (prof) q0 = SDL_GetTicksNS();
    if (res) gres_prepare(cb, cp->ryu ? cp->ryu_storage_slots : UINT16_MAX);
    else if (gfast) gfast_prepare(cb, cp->ryu ? cp->ryu_storage_slots : UINT16_MAX);
    if (prof) prof_disp_gf += SDL_GetTicksNS() - q0;
    gres_hold = false;  // (a command the setup below records ends the run; this dispatch keeps its pinned ranges)
    {   // SwitchRecomp: SWR_LAS_CS_STATS=1 logs, every 2 s, the busiest compute shaders: dispatches, and bytes copied to the fast buffer
        static int on = -1;
        if (on < 0) on = getenv("SWR_LAS_CS_STATS") != NULL;
        if (on) {
            static struct { uint64_t code; uint32_t n; uint64_t bytes; bool ryu; } t[64];
            static int nt; static uint64_t last;
            int i = 0;
            uint64_t code = st.program->stages[5].code_addr, by = 0;
            for (int k = 0; k < gfast_n; k++) by += gfast_cp[k].size;
            while (i < nt && t[i].code != code) i++;
            if (i == nt && nt < 64) { t[i].code = code; t[i].ryu = cp->ryu; nt++; }
            if (i < 64) { t[i].n++; t[i].bytes += by; }
            uint64_t now = SDL_GetTicks();
            if (now - last >= 2000) {
                last = now;
                LOG("[csstats]");
                for (int pick = 0; pick < 5; pick++) {
                    int b = -1;
                    for (int k = 0; k < nt; k++) if (t[k].n && (b < 0 || t[k].bytes > t[b].bytes)) b = k;
                    if (b < 0) break;
                    LOG(" %llx%s x%u %lluMB;", (unsigned long long)t[b].code, t[b].ryu ? "(ryu)" : "", t[b].n, (unsigned long long)(t[b].bytes >> 20));
                    t[b].n = 0; t[b].bytes = 0;
                }
                for (int k = 0; k < nt; k++) t[k].n = 0, t[k].bytes = 0;
                LOG("\n");
            }
        }
    }
    if (prof) q0 = SDL_GetTicksNS();
    uint32_t cdyn[MAX_BIND], ncdyn = 0;
    VkDescriptorSet ds = stage_set(&cp->p, cp->p.set_layout[0], 0, 5, cp->si, NULL, NULL, gx, gy, gz, NULL, cdyn, &ncdyn);
    if (prof) prof_disp_set += SDL_GetTicksNS() - q0;
    // Graphics and transfer commands preserve compute state. A pipeline
    // change can change descriptor layout compatibility, so rebind set 0.
    Sub *submission = &subs[cur_sub];
    if (submission->compute_pipeline != cp->pipe) {
        rec_CmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, cp->pipe);
        submission->compute_pipeline = cp->pipe;
        submission->compute_set = VK_NULL_HANDLE;
    }
    if (submission->compute_set != ds || ncdyn) {  // (dynamic offsets: bound every time, the set may repeat)
        rec_CmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, cp->p.layout, 0, 1, &ds, ncdyn, ncdyn ? cdyn : NULL);
        submission->compute_set = ncdyn ? VK_NULL_HANDLE : ds;
    }
    if (gc_shift && cp->si->uses_gmem && !cp->ryu) gmem_chunk_bind(cb, VK_PIPELINE_BIND_POINT_COMPUTE, cp->p.layout, GMEM_CHUNK_SET(STAGE_COMPUTE), 1u << STAGE_COMPUTE);
    rec_CmdDispatch(cb, gx, gy, gz);
    bool in_table = res && gfast_n > 0;  // (its stores went to the run's ranges: kept ones stay)
    if (res) gres_finish(cp->si->uses_gmem_store, !cp->ryu);
    else if (gfast && cp->si->uses_gmem_store)
        gfast_finish(cb, !cp->ryu);  // fallback shaders do not write the GLSL report stamps
    keep_own = in_table;
    if (cp->si->uses_gmem_store) vc_mark_sbufs(5);
    keep_own = false;
    stat_dispatches++;
}

// ================================================================== draws
static void debug_draw(Prog *pr, CmdRec *r, bool indexed);

// Quads / fans / polygons as a 32-bit triangle index list.
static uint32_t *expand_indices(uint32_t mode, uint32_t count, const void *indices, int itype, uint32_t first, uint32_t *out_count) {
    uint32_t tris = mode == 7 ? count / 4 * 2 : count >= 3 ? count - 2 : 0;
    uint32_t *out = malloc(tris * 3 * 4 + 4);
    uint32_t n = 0;
#define IDX(i) (indices ? (itype == 0 ? ((const uint8_t *)indices)[i] : itype == 1 ? ((const uint16_t *)indices)[i] : ((const uint32_t *)indices)[i]) : first + (i))
    if (mode == 7) {
        for (uint32_t q = 0; q + 3 < count; q += 4) {
            out[n++] = IDX(q); out[n++] = IDX(q + 1); out[n++] = IDX(q + 2);
            out[n++] = IDX(q); out[n++] = IDX(q + 2); out[n++] = IDX(q + 3);
        }
    } else {
        for (uint32_t i = 1; i + 1 < count; i++) { out[n++] = IDX(0); out[n++] = IDX(i); out[n++] = IDX(i + 1); }
    }
#undef IDX
    *out_count = n;
    return out;
}

static bool topology(uint32_t mode, VkPrimitiveTopology *t, uint8_t *cls) {
    switch (mode) {
    case 0: *t = VK_PRIMITIVE_TOPOLOGY_POINT_LIST; *cls = 0; return true;
    case 1: *t = VK_PRIMITIVE_TOPOLOGY_LINE_LIST; *cls = 1; return true;
    case 3: *t = VK_PRIMITIVE_TOPOLOGY_LINE_STRIP; *cls = 1; return true;
    case 4: *t = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST; *cls = 2; return true;
    case 5: *t = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP; *cls = 2; return true;
    default: *t = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST; *cls = 2; return false;
    }
}

// The draw's state as a variant record (shader_prep.h; as renderer.m: both backends record the same lines)
static void rec_from_state(ShaderRec *r, bool flip_x, uint32_t mode) {
    memset(r, 0, sizeof *r);
    r->kind = 'G';
    r->vs = shader_stage_hash(&st.program->stages[0]);
    r->fs = shader_stage_hash(&st.program->stages[1]);
    r->flags = (nvn_window_origin() == 0 ? SR_FLIP_Y : 0) | (nvn_depth_mode() == 0 ? SR_DEPTH_MINUS_ONE : 0) | (flip_x ? SR_FLIP_X : 0);
    r->nattrib = (uint8_t)(st.nattrib < 16 ? st.nattrib : 16);
    memcpy(r->attrib, st.attrib, sizeof r->attrib[0] * r->nattrib);
    r->nstream = (uint8_t)(st.nstream < 16 ? st.nstream : 16);
    memcpy(r->stream, st.stream, sizeof r->stream[0] * r->nstream);
    r->ncolor = (uint8_t)(st.rt.ncolor < 8 ? st.rt.ncolor : 8);
    r->samples = 1;
    for (int i = 0; i < r->ncolor; i++) {
        NvnTexture *t = st.rt.color[i];
        if (!t) continue;
        r->color[i] = t->format;
        if (st.rt.has_cview[i] && (st.rt.cview[i].setmask & 4)) r->cview[i] = st.rt.cview[i].format;
        if (t->samples > 1) r->samples = t->samples;
        r->channel_mask |= st.channel_mask & (0xFu << (i * 4));
        if (((st.color_state[0] >> i) & 1) && !rt_kind(t->format)) {
            r->blend_on |= (uint8_t)(1u << i);
            memcpy(r->blend[i], st.blend[i], 8);
        }
    }
    if (st.rt.depth) {
        r->depth = st.rt.depth->format;
        if (!r->ncolor && st.rt.depth->samples > 1) r->samples = st.rt.depth->samples;
    }
    r->a2c = st.ms[0xC] != 0;
    r->topo = shader_topo_class(mode);
    r->poly_fill = st.poly[2] != 1;
}

// LARECOMP_PREP_CHECK=1 (diagnostics): a pipeline the game builds although its shaders were prepared - logs the
// fields its key differs in from the closest prepared pipeline of the same shaders (and the draw's variant record)
static bool prep_check_on(void) {
    static int v = -1;
    if (v < 0) v = getenv("LARECOMP_PREP_CHECK") && atoi(getenv("LARECOMP_PREP_CHECK"));
    return v;
}

// Fields of two pipeline keys that differ: their number, and (out) "field: prepared / draw" for each
static int pk_diff(const PipeKey *a, const PipeKey *b, char *out, size_t n) {
    int d = 0;
    size_t o = 0;
    if (out && n) out[0] = 0;
#define PKD(cond, ...) do { if (cond) { d++; if (out && o < n) o += (size_t)snprintf(out + o, n - o, __VA_ARGS__); } } while (0)
    PKD(a->prog != b->prog, " program %p/%p (ready %d/%d);", (void *)a->prog, (void *)b->prog, a->prog ? (int)a->prog->state : -1,
        b->prog ? (int)b->prog->state : -1);
    PKD(a->ncolor != b->ncolor, " ncolor %u/%u;", a->ncolor, b->ncolor);
    for (int i = 0; i < 8; i++) PKD(a->color[i] != b->color[i], " color%d %d/%d;", i, a->color[i], b->color[i]);
    PKD(a->depth != b->depth, " depth %d/%d;", a->depth, b->depth);
    PKD(a->stencil != b->stencil, " stencil %d/%d;", a->stencil, b->stencil);
    PKD(a->samples != b->samples, " samples %u/%u;", a->samples, b->samples);
    PKD(a->attr_mask != b->attr_mask, " attr_mask %#x/%#x;", a->attr_mask, b->attr_mask);
    for (int i = 0; i < 32; i++) {
        PKD(a->attr_fmt[i] != b->attr_fmt[i], " attr%d fmt %u/%u;", i, a->attr_fmt[i], b->attr_fmt[i]);
        PKD(a->attr_off[i] != b->attr_off[i], " attr%d off %u/%u;", i, a->attr_off[i], b->attr_off[i]);
        PKD(a->attr_bind[i] != b->attr_bind[i], " attr%d bind %u/%u;", i, a->attr_bind[i], b->attr_bind[i]);
    }
    PKD(a->used_streams != b->used_streams, " streams %#x/%#x;", a->used_streams, b->used_streams);
    for (int s = 0; s < 17; s++) {
        PKD(a->stride[s] != b->stride[s], " stride%d %u/%u;", s, a->stride[s], b->stride[s]);
        PKD(a->divisor[s] != b->divisor[s], " divisor%d %u/%u;", s, a->divisor[s], b->divisor[s]);
    }
    for (int i = 0; i < 8; i++) {
        PKD(memcmp(a->blend[i], b->blend[i], 8), " blend%d differs;", i);
        PKD(a->write_mask[i] != b->write_mask[i], " write_mask%d %#x/%#x;", i, a->write_mask[i], b->write_mask[i]);
    }
    PKD(a->blend_on != b->blend_on, " blend_on %#x/%#x;", a->blend_on, b->blend_on);
    PKD(a->a2c != b->a2c, " a2c %u/%u;", a->a2c, b->a2c);
    PKD(a->topo_class != b->topo_class, " topo %u/%u;", a->topo_class, b->topo_class);
    PKD(a->poly_fill != b->poly_fill, " fill %u/%u;", a->poly_fill, b->poly_fill);
    if (!d && memcmp(a, b, sizeof *a)) {  // (no field differs: other bytes - padding)
        const uint8_t *x = (const uint8_t *)a, *y = (const uint8_t *)b;
        for (size_t i = 0; i < sizeof *a; i++) PKD(x[i] != y[i], " byte %zu %02x/%02x;", i, x[i], y[i]);
    }
#undef PKD
    return d;
}

static void prep_check(const PipeKey *k, uint64_t vh, uint64_t fh, const ShaderRec *rec) {
    char line[2048], diff[2048] = "";
    shader_rec_format(rec, line, sizeof line);
    int nprep = 0, best_d = 1 << 30, progs = 0;
    pthread_mutex_lock(&prep_lock);
    for (size_t i = 0; i < prep_progs_cap; i++) {
        Prog *q = prep_progs[i].obj;
        if (prep_progs[i].key && q && q->prep_vh == vh && q->prep_fh == fh) progs++;
    }
    const Pipe *best = NULL;
    for (size_t i = 0; i < prep_pipes_cap; i++) {
        const Pipe *p = prep_pipes[i].obj;
        if (!prep_pipes[i].key || !p || p->k.prog->prep_vh != vh || p->k.prog->prep_fh != fh) continue;
        nprep++;
        int d = pk_diff(&p->k, k, NULL, 0);
        if (d < best_d) best_d = d, best = p;
    }
    if (best) pk_diff(&best->k, k, diff, sizeof diff);
    pthread_mutex_unlock(&prep_lock);
    LOG("[prepcheck] %016llx %016llx: program %s (%d prepared with these shaders), %d prepared pipelines, closest "
        "differs (prepared/draw) in:%s\n[prepcheck]   draw: %s\n", (unsigned long long)vh, (unsigned long long)fh,
        k->prog->prep_vh ? "prepared" : "not prepared", progs, nprep, best ? diff : " (none)", line);
}

// (MUA3 sparks diagnostic) Blended quads / triangles / strips whose float position attribute makes one primitive far
// larger than the rest of its draw (the yellow wedges): the draw and that primitive's vertices as the game wrote them,
// every frame (no F3), 40 primitives a run. Off unless SWR_FX_SCAN=1 (it reads every blended draw's vertices).
static void fx_vertex_line(const uint8_t *base, uint32_t sd, uint32_t v, int s, char *ln, size_t cap) {
    int m = 0; ln[0] = 0;
    for (int a = 0; a < st.nattrib && a < 16 && m < (int)cap - 60; a++) {
        uint32_t at = st.attrib[a], f = at & 0xFF, as = (at >> 8) & 0x1F, ao = at >> 13;
        if ((int)as != s || !f || ao >= sd) continue;
        const uint8_t *p = base + (uint64_t)v * sd + ao;
        if (f == 0x2e) { float fv[4]; memcpy(fv, p, 16); m += snprintf(ln + m, cap - m, " a%d(%.5g,%.5g,%.5g,%.5g)", a, fv[0], fv[1], fv[2], fv[3]); }
        else if (f == 0x16 || f == 0x0a) { float fv[2]; memcpy(fv, p, 8); m += snprintf(ln + m, cap - m, " a%d(%.5g,%.5g)", a, fv[0], fv[1]); }
        else if (f == 0x29 || f == 0x11) {
            int nc = f == 0x29 ? 4 : 2;
            m += snprintf(ln + m, cap - m, " a%d(", a);
            for (int k = 0; k < nc; k++) { uint16_t hv; memcpy(&hv, p + 2 * k, 2); m += snprintf(ln + m, cap - m, "%s%.4g", k ? "," : "", unpack_half(hv)); }
            m += snprintf(ln + m, cap - m, ")");
        } else { uint32_t w; memcpy(&w, p, 4); m += snprintf(ln + m, cap - m, " a%d[%x](%08x)", a, f, w); }
    }
}
static int fx_cmpf(const void *a, const void *b) { float x = *(const float *)a, y = *(const float *)b; return x < y ? -1 : x > y; }
static void fx_outlier_scan(Prog *pr, CmdRec *r, bool indexed) {
    static int on = -1, nlogged;
    if (on < 0) { const char *e = getenv("SWR_FX_SCAN"); on = e && atoi(e) != 0; }
    if (!on || nlogged >= 40) return;
    uint32_t mode = (uint32_t)r->x[0];
    if (mode != 4 && mode != 5 && mode != 7) return;
    int pa = -1;  // the first float xyz attribute
    for (int a = 0; a < st.nattrib && a < 16; a++) {
        uint32_t f = st.attrib[a] & 0xFF;
        if (f == 0x2e || f == 0x29) { pa = a; break; }
    }
    if (pa < 0) return;
    uint32_t at = st.attrib[pa], pf = at & 0xFF, ps = (at >> 8) & 0x1F, po = at >> 13;
    uint32_t sd = st.stream[ps][0];
    if (ps >= 16 || !sd || !st.vbuf[ps].addr || st.stream[ps][1]) return;  // (per-vertex positions only)
    const uint8_t *vb = (const uint8_t *)swr_las_pointer(st.vbuf[ps].addr);
    if (!vb) return;
    uint64_t nvb = st.vbuf[ps].size / sd;
    uint32_t cnt = (uint32_t)r->x[2], first = indexed ? 0 : (uint32_t)r->x[1];
    int32_t bv = indexed ? (int32_t)r->x[4] : 0;
    const uint8_t *ix = indexed && r->x[3] ? (const uint8_t *)swr_las_pointer(r->x[3]) : NULL;
    uint32_t it = indexed ? (uint32_t)r->x[1] : 0;
    if (indexed && !ix) return;
    uint32_t restart = st.prim_restart ? st.restart_index : 0xFFFFFFFFu;
    enum { MAXP = 4096 };
    static float ext[MAXP], srt[MAXP];
    static uint32_t pfirst[MAXP];
    uint32_t np = 0, per = mode == 7 ? 4 : 3, step = mode == 5 ? 1 : per;
    #define FXI(i) (ix ? (it == 0 ? ix[i] : it == 1 ? ((const uint16_t *)ix)[i] : ((const uint32_t *)ix)[i]) : first + (i))
    for (uint32_t i = 0; i + per <= cnt && np < MAXP; i += step) {
        float p[4][3]; bool ok = true;
        for (uint32_t c = 0; c < per && ok; c++) {
            uint32_t vi = FXI(i + c);
            if (ix && vi == restart) { ok = false; break; }
            int64_t v = (int64_t)vi + bv;
            if (v < 0 || (uint64_t)v >= nvb) { ok = false; break; }
            const uint8_t *q = vb + (uint64_t)v * sd + po;
            if (pf == 0x2e) memcpy(p[c], q, 12);
            else for (int k = 0; k < 3; k++) { uint16_t hv; memcpy(&hv, q + 2 * k, 2); p[c][k] = unpack_half(hv); }
        }
        if (!ok) continue;
        float e = 0;
        for (uint32_t c = 1; c < per; c++) {
            float dx = p[c][0] - p[0][0], dy = p[c][1] - p[0][1], dz = p[c][2] - p[0][2], d = dx * dx + dy * dy + dz * dz;
            if (!(d == d)) d = 3.0e38f;  // (NaN: an outlier)
            if (d > e) e = d;
        }
        ext[np] = e; pfirst[np] = i; np++;
    }
    if (np < 4) return;
    memcpy(srt, ext, np * sizeof(float));
    qsort(srt, np, sizeof(float), fx_cmpf);
    float med = srt[np / 2];
    if (!(med > 0)) return;
    for (uint32_t k = 0; k < np && nlogged < 40; k++) {
        if (!(ext[k] > med * 64.0f)) continue;  // (squared lengths: 8x the median size)
        nlogged++;
        uint64_t pv = pr->prep_vh ? pr->prep_vh : shader_stage_hash(&st.program->stages[0]);
        LOG("[fxscan] frame %llu vs %016llx fs %016llx mode %u %s count %u first %u base %d prims %u: prim at %u size %.4g x median %.4g "
            "(stream %u %llx+%llu stride %u, pos a%d fmt %x)\n", (unsigned long long)renderer_present_count(), (unsigned long long)pv,
            (unsigned long long)g_cur_fs_hash, mode, indexed ? "indexed" : "plain", cnt, first, bv, np, pfirst[k],
            sqrtf(ext[k] / med), sqrtf(med), ps, (unsigned long long)st.vbuf[ps].addr, (unsigned long long)st.vbuf[ps].size, sd, pa, pf);
        uint32_t lo = pfirst[k] >= per ? pfirst[k] - per : 0, hi = pfirst[k] + 2 * per;  // (the primitive and its neighbours)
        for (uint32_t i = lo; i < hi && i < cnt; i++) {
            uint32_t vi = FXI(i);
            int64_t v = (int64_t)vi + bv;
            if (v < 0 || (uint64_t)v >= nvb) { LOG("[fxscan]   [%u] v%u: (outside the buffer)\n", i, vi); continue; }
            char ln[700];
            fx_vertex_line(vb, sd, (uint32_t)v, (int)ps, ln, sizeof ln);
            LOG("[fxscan]   %s[%u] v%lld:%s\n", i >= pfirst[k] && i < pfirst[k] + per ? "*" : " ", i, (long long)v, ln);
        }
    }
    #undef FXI
}

static void draw_(CmdRec *r, bool indexed);
static void draw(CmdRec *r, bool indexed) {
    PROF_T0();
    draw_(r, indexed);
    PROF_ADD(prof_draw);
}

// ---- SwitchRecomp: what MUA3 draws through and LAS never had (the executor dropped these commands).
static uint32_t las_index_size(uint32_t itype) { return itype == 0 ? 1 : itype == 1 ? 2 : 4; }
// nvnCommandBufferDrawElementsIndirect(cmd, mode, type, indexBuffer, indirectBuffer): count, instances, first index,
// base vertex, base instance. Read here, in translation order, so what las_gs_emulate wrote before it is seen.
static VkBuffer g_ind_buf; static VkDeviceSize g_ind_off;  // (draw_) this draw's arguments are read by the GPU
static bool g_gs_dirty;  // a geometry stage stored since the last barrier
// The culling stage's stores -> the indirect draw's arguments and indices: much cheaper than a full barrier, and these come per object.
static void gs_barrier(VkCommandBuffer cb) {
    VkMemoryBarrier2 mb = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2, .srcStageMask = VK_PIPELINE_STAGE_2_GEOMETRY_SHADER_BIT,
                           .srcAccessMask = VK_ACCESS_2_SHADER_WRITE_BIT,
                           .dstStageMask = VK_PIPELINE_STAGE_2_DRAW_INDIRECT_BIT | VK_PIPELINE_STAGE_2_INDEX_INPUT_BIT | VK_PIPELINE_STAGE_2_GEOMETRY_SHADER_BIT,
                           .dstAccessMask = VK_ACCESS_2_INDIRECT_COMMAND_READ_BIT | VK_ACCESS_2_INDEX_READ_BIT | VK_ACCESS_2_SHADER_READ_BIT | VK_ACCESS_2_SHADER_WRITE_BIT};
    VkDependencyInfo di = {.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .memoryBarrierCount = 1, .pMemoryBarriers = &mb};
    rec_CmdPipelineBarrier2(cb, &di);
}
static bool cpu_gs(void) { static int v = -1; if (v < 0) v = getenv("SWR_LAS_CPU_GS") != NULL; return v; }
static void las_draw_elements_indirect(CmdRec *r) {
    if (!r->x[3]) return;
    // SwitchRecomp: the arguments are the culling stage's output, written by the GPU earlier in this same queue: the GPU reads them.
    if (!cpu_gs() && gsm_buf && gsm_has(r->x[3]) && (uint32_t)r->x[1] != 0) {  // (the culling stage's own arguments)
        if (g_gs_dirty) { g_gs_dirty = false; vk_end_pass(); gs_barrier(vk_cmd()); }
        const uint32_t *ca = (const uint32_t *)swr_las_pointer(r->x[3]);
        CmdRec d;
        memset(&d, 0, sizeof d);
        d.op = CMD_DRAW_ELEMENTS; d.size = sizeof d;
        d.x[0] = r->x[0]; d.x[1] = r->x[1]; d.x[2] = 1; d.x[3] = r->x[2];
        d.x[5] = ca[4]; d.x[6] = ca[1];
        g_ind_buf = gsm_buf; g_ind_off = r->x[3] - gsm_base;
        draw(&d, true);
        g_ind_buf = VK_NULL_HANDLE;
        return;
    }
    if (!cpu_gs() && gc_lazy && gc_shift && r->x[3] >= HEAP_BASE && (uint32_t)r->x[1] != 0) {
        uint64_t aoff = r->x[3] - HEAP_BASE;
        int k = (int)(aoff >> gc_shift);
        uint64_t in = aoff - ((uint64_t)k << gc_shift);
        if (k < gc_n && (gc[k].buf || gc_import(k)) && in + 20 <= gc[k].size) {
            if (g_gs_dirty) { g_gs_dirty = false; vk_end_pass(); gs_barrier(vk_cmd()); }
            const uint32_t *ca = (const uint32_t *)swr_las_pointer(r->x[3]);
            CmdRec d;
            memset(&d, 0, sizeof d);
            d.op = CMD_DRAW_ELEMENTS; d.size = sizeof d;
            d.x[0] = r->x[0]; d.x[1] = r->x[1]; d.x[2] = 1; d.x[3] = r->x[2];
            d.x[5] = ca[4]; d.x[6] = ca[1];  // (only sizes vertex data copies; the GPU reads its own)
            g_ind_buf = gc[k].buf; g_ind_off = in;
            draw(&d, true);
            g_ind_buf = VK_NULL_HANDLE;
            return;
        }
    }
    const uint32_t *a = (const uint32_t *)swr_las_pointer(r->x[3]);
    static int nlog;
    if (nlog < 12 && getenv("SWR_LAS_LOG_INDIRECT")) { nlog++; LOG("[indirect] elements args %llx: count %u inst %u first %u bv %d bi %u (index %llx)\n", (unsigned long long)r->x[3], a[0], a[1], a[2], (int)a[3], a[4], (unsigned long long)r->x[2]); }
    if (!a[0] || !a[1]) return;
    CmdRec d;
    memset(&d, 0, sizeof d);
    d.op = CMD_DRAW_ELEMENTS; d.size = sizeof d;
    d.x[0] = r->x[0]; d.x[1] = r->x[1]; d.x[2] = a[0];
    d.x[3] = r->x[2] + (uint64_t)a[2] * las_index_size((uint32_t)r->x[1]);
    d.x[4] = (uint64_t)(int64_t)(int32_t)a[3]; d.x[5] = a[4]; d.x[6] = a[1];
    draw(&d, true);
}
// nvnCommandBufferDrawArraysIndirect(cmd, mode, indirectBuffer): count, instances, first, base instance. Compute-made
// arguments are whatever has landed in guest memory at this point (at worst the previous frame's).
static void las_draw_arrays_indirect(CmdRec *r) {
    if (!r->x[1]) return;
    const uint32_t *a = (const uint32_t *)swr_las_pointer(r->x[1]);
    if (!a[0] || !a[1]) return;
    CmdRec d;
    memset(&d, 0, sizeof d);
    d.op = CMD_DRAW_ARRAYS; d.size = sizeof d;
    d.x[0] = r->x[0]; d.x[1] = a[2]; d.x[2] = a[0]; d.x[3] = a[3]; d.x[4] = a[1];
    draw(&d, false);
}
// MUA3's depth prepass binds a culling geometry shader: it appends each visible triangle's vertex numbers (base vertex
// included) to a list (GS storage slot 1) and adds 3 to a counter (slot 0), which an indirect draw of the material pass
// then uses. Geometry shaders aren't translated, so its output is made here with nothing culled (as the ANGLE path did).
// SwitchRecomp: before a culling draw: the window over its storage, and the game's arguments (slot 0) brought in once per submission.
static void las_gs_prepare(CmdRec *r) {
    if (cpu_gs() || !st.program || !(st.program->stage_mask & 4)) return;
    uint64_t a0 = st.sbuf[2][0].addr, s0 = st.sbuf[2][0].size;
    if (!a0 || !s0 || !st.sbuf[2][1].addr) return;
    gsm_place(a0);
    if (!gsm_has(st.sbuf[2][1].addr)) {
        static int warned;
        if (warned++ < 8) LOG("[gs] list %llx is outside the window at %llx (counters %llx)\n", (unsigned long long)st.sbuf[2][1].addr, (unsigned long long)gsm_base, (unsigned long long)a0);
    }
    {   // (once per frame: a frame has many submissions, and the stage's counters must keep counting across them)
        extern uint64_t renderer_exec_frame(void);
        uint64_t fr = renderer_exec_frame();
        if (gsm_seq != fr) { gsm_seq = fr; gsm_ncopied = 0; }
    }
    for (int i = 0; i < gsm_ncopied; i++) if (a0 >= gsm_copied[i].lo && a0 < gsm_copied[i].hi) return;  // (reloading would undo this frame's counting)
    if (gsm_ncopied < 64) { gsm_copied[gsm_ncopied].lo = a0; gsm_copied[gsm_ncopied].hi = a0 + s0; gsm_ncopied++; }
    { static uint64_t total; static int nl_; total++; if (total % 500 == 1 && nl_++ < 8) LOG("[gs] arguments %llx+%llu brought in (%llu so far, %d this frame)\n", (unsigned long long)a0, (unsigned long long)s0, (unsigned long long)total, gsm_ncopied); }
    if (a0 - gsm_base + s0 > GSM_SIZE) s0 = GSM_SIZE - (a0 - gsm_base);
    vk_end_pass();
    VkCommandBuffer cb = vk_cmd();
    VkBufferCopy c = {a0 - HEAP_BASE, a0 - gsm_base, s0};
    gmem_copy(cb, gsm_buf, &c, 1, false);
    vk_full_barrier(cb);
    (void)r;
}
static void las_gs_emulate(CmdRec *r) {
    static int off = -1;
    if (off < 0) off = getenv("SWR_LAS_NO_GS") != NULL || !cpu_gs();  // (SWR_LAS_CPU_GS=1: the old CPU stand-in, diagnostics only)
    if (off || !st.program || !(st.program->stage_mask & 4) || (uint32_t)r->x[0] != 4) return;
    {   // SwitchRecomp: SWR_LAS_DUMP_GS=<dir>: each distinct culling geometry shader's raw code, its constants and how it is bound
        const char *dd = getenv("SWR_LAS_DUMP_GS");
        static uint64_t seen[64]; static int nseen;
        uint64_t ga = st.program->stages[2].code_addr; int i = 0;
        while (dd && i < nseen && seen[i] != ga) i++;
        if (dd && i == nseen && nseen < 64) {
            NvnShaderStage *s = &st.program->stages[2];
            seen[nseen++] = ga;
            char pth[512]; snprintf(pth, sizeof pth, "%s/gs_%llx.bin", dd, (unsigned long long)ga);
            FILE *df = fopen(pth, "wb");
            size_t n = s->const_offset ? s->const_offset : 0x10000;
            if (df) { fwrite(swr_las_pointer(ga), 1, n, df); fclose(df); }
            LOG("[gs] dumped %llx: code %zu, const %u, vs %llx fs %llx, sb0 %llx+%llu sb1 %llx+%llu sb2 %llx+%llu, indexed draw mode %u count %u inst %u\n", (unsigned long long)ga, n, s->const_size,
                (unsigned long long)st.program->stages[0].code_addr, (unsigned long long)st.program->stages[1].code_addr,
                (unsigned long long)st.sbuf[2][0].addr, (unsigned long long)st.sbuf[2][0].size, (unsigned long long)st.sbuf[2][1].addr, (unsigned long long)st.sbuf[2][1].size,
                (unsigned long long)st.sbuf[2][2].addr, (unsigned long long)st.sbuf[2][2].size, (uint32_t)r->x[0], (uint32_t)r->x[2], (uint32_t)r->x[5]);
        }
    }
    uint64_t ca = st.sbuf[2][0].addr, la = st.sbuf[2][1].addr, lsize = st.sbuf[2][1].size;
    uint32_t count = (uint32_t)r->x[2] / 3 * 3;
    if (!ca || !la || !lsize || !count || !r->x[3]) return;
    uint32_t *counter = (uint32_t *)swr_las_pointer(ca);
    uint32_t old = *counter, isz = las_index_size((uint32_t)r->x[1]);
    static int nlog;
    if (nlog < 12 && getenv("SWR_LAS_LOG_INDIRECT")) { nlog++; LOG("[gs] counter %llx = %u, list %llx size %llu, adding %u\n", (unsigned long long)ca, old, (unsigned long long)la, (unsigned long long)lsize, count); }
    if ((uint64_t)old + count > lsize / 4) return;
    uint32_t *out = (uint32_t *)swr_las_pointer(la) + old;
    const uint8_t *in = (const uint8_t *)swr_las_pointer(r->x[3]);
    int32_t bv = (int32_t)r->x[4];
    for (uint32_t k = 0; k < count; k++) {
        uint32_t v = isz == 1 ? in[k] : isz == 2 ? ((const uint16_t *)in)[k] : ((const uint32_t *)in)[k];
        out[k] = v + (uint32_t)bv;
    }
    *counter = old + count;
}
static uint64_t prof_tp_;
static void draw_(CmdRec *r, bool indexed) {
    if (prof) prof_tp_ = SDL_GetTicksNS();
    if (!st.program) { SKIP(SK_NO_PROGRAM); return; }
    ShaderKey vkey = {0}, fkey = {0};
    vkey.glsl = fkey.glsl = 1;
    vkey.flip_y = fkey.flip_y = nvn_window_origin() == 0;
    vkey.depth_minus_one = nvn_depth_mode() == 0;
    for (int i = 0; i < st.nattrib; i++) vkey.attr_kind[i] = (uint8_t)attr_kind(st.attrib[i] & 0xFF);
    for (int i = 0; i < st.rt.ncolor; i++) if (st.rt.color[i]) fkey.rt_kind[i] = (uint8_t)rt_kind(st.rt.color[i]->format);
    buffer_texture_key(&vkey,0,&st.program->stages[0]);buffer_texture_key(&fkey,1,&st.program->stages[1]);
    Prog *pr = get_program(st.program, &vkey, &fkey);
    if (pr) wait_built(&pr->state, pr);
    if (!pr || atomic_load(&pr->state) != 1) { SKIP(!pr ? SK_NO_STAGES : atomic_load(&pr->state) == 2 ? SK_PROG_FAILED : SK_PROG_BUILDING); return; }
    g_mirror_w = 0;
    dl_note("    draw vs %llx fs %llx", (unsigned long long)st.program->stages[0].code_addr, (unsigned long long)st.program->stages[1].code_addr);
    {   // SWR_LAS_SKIP_FS=<hex>,<hex>: skip draws of these fragment shaders (by code address: stable across runs)
        static uint64_t sk[32]; static int nsk = -1;
        if (nsk < 0) { nsk = 0; for (const char *p = getenv("SWR_LAS_SKIP_FS"); p && *p && nsk < 32;) { sk[nsk++] = strtoull(p, (char **)&p, 16); while (*p == 0x2c) p++; } }
        for (int i = 0; i < nsk; i++) if (sk[i] == st.program->stages[1].code_addr) { SKIP(SK_DEBUG_SKIP); return; }
    }
    {   // mirror mode (runtime/hle/mirror.c; as renderer.m): the scene's composite into the window image is mirrored
        extern bool mirror_draw(bool composite);
        extern bool mirror_scene_size(uint32_t sw, uint32_t sh, uint32_t w, uint32_t h);
        bool composite = false;
        if (st.rt.ncolor && st.rt.color[0] && renderer_texture_presented(st.rt.color[0]) && !(st.color_state[0] & 1) &&
            r->x[2] <= 6 && st.viewport[0][0] == 0 && st.viewport[0][1] == 0 &&
            st.viewport[0][2] >= st.rt.color[0]->width && st.viewport[0][3] >= st.rt.color[0]->height && pr->fi->ntex) {
            NvnTexture *t0 = shader_texture_object(1, &pr->fi->tex[0]);
            composite = t0 && mirror_scene_size(t0->width, t0->height, st.rt.color[0]->width, st.rt.color[0]->height);
            extern void scene_size_log(bool composite, uint32_t sw, uint32_t sh, uint32_t w, uint32_t h);
            if (t0) scene_size_log(composite, t0->width, t0->height, st.rt.color[0]->width, st.rt.color[0]->height);
        }
        if (mirror_draw(composite)) {
            vkey.flip_x = fkey.flip_x = true;
            pr = get_program(st.program, &vkey, &fkey);
            if (pr) wait_built(&pr->state, pr);
            if (!pr || atomic_load(&pr->state) != 1) { SKIP(!pr ? SK_NO_STAGES : atomic_load(&pr->state) == 2 ? SK_PROG_FAILED : SK_PROG_BUILDING); return; }
            g_mirror_w = (float)st.rt.color[0]->width;
        }
    }
    snap_apply(0, pr->vi->ssbo_read);  // (overlap) the storage slots the shaders read: a copy where the CPU rewrites the range
    snap_apply(1, pr->fi->ssbo_read);
    {   // fragment-shader hash: interior backdrop detection (widescreen), skip lists, item twinkle (renderer.m)
        static uint64_t last_fs, last_hash;
        uint64_t fs = st.program->stages[1].code_addr;
        if (fs != last_fs) {
            last_fs = fs;
            last_hash = fs ? hmix(1469598103934665603ull, swr_las_pointer(fs + 0x30), 0x200) : 0;
        }
        static uint64_t skip[16];
        static int nskip = -1;
        if (nskip < 0) {
            nskip = 0;
            for (const char *p = getenv("LARECOMP_SKIP_FSHASH"); p && *p && nskip < 16;) {
                skip[nskip++] = strtoull(p, (char **)&p, 16);
                while (*p == ',') p++;
            }
        }
        for (int i = 0; i < nskip; i++) if (last_hash == skip[i]) { SKIP(SK_DEBUG_SKIP); return; }
        extern bool pot_level_active(void);
        if (last_hash == 0xa2177dbb72197bd9ull && pot_level_active()) { SKIP(SK_HIDDEN); return; }
        if (g_debug_frame && getenv("LARECOMP_LOG_FSHASH")) LOG("[fshash] fs=%llx hash %016llx\n", (unsigned long long)fs, (unsigned long long)last_hash);
        g_cur_fs_hash = last_hash;
        extern void widescreen_backdrop_seen(uint64_t hash);
        if (last_hash) widescreen_backdrop_seen(last_hash);
        extern void widescreen_scene_ubo(const float *u, uint64_t size);  // (the camera's view-projection)
        if (st.ubuf[0][5].addr) widescreen_scene_ubo((const float *)swr_las_pointer(st.ubuf[0][5].addr), st.ubuf[0][5].size);
    }
    if (g_debug_frame) debug_draw(pr, r, indexed);
    if (ct_on()) ct_draw(pr, "draw");
    {   // SwitchRecomp: after an F3 screenshot (device.c arms it), the fragment textures each draw of the next frame
        // samples - size, levels the game made / the image has, format - once per texture, with the draw's fs hash
        extern _Atomic int g_tex_report;
        static NvnTexture *seen[512]; static int nseen, armed;
        if (atomic_load(&g_tex_report) == 1) { if (!armed) { armed = 1; nseen = 0; LOG("[texrep] ===== textures of the frame after the screenshot =====\n"); }
            for (int i = 0; i < pr->fi->ntex && nseen < 512; i++) {
                NvnTexture *t = shader_texture_object(1, &pr->fi->tex[i]);
                if (!t) continue;
                int k = 0; while (k < nseen && seen[k] != t) k++;
                if (k < nseen) continue;
                seen[nseen++] = t;
                TexBackend *tb = t->backend;
                LOG("[texrep] fs %016llx slot %d: %ux%u levels %u (image %u) format %#x target %u%s%s\n", (unsigned long long)g_cur_fs_hash, i,
                    t->width, t->height, t->levels, tb ? tb->levels : 0, t->format, t->target, tb && tb->scalable ? " scaled" : "",
                    tb && tb->astc_bw ? " astc" : "");
            }
        } else armed = 0;
    }
    {   // SwitchRecomp texture upscaling (textures.c): a skinned mesh (a character) has its fragment textures made 2x
        // larger once. Skinned: the vertex shader reads a constant buffer at a computed index (the bone palette;
        // MUA3's bone indices are normalized bytes, not integers), or integer vertex attributes.
        bool skinned = pr->vi->cbuf_dynamic != 0;
        for (int i = 0; i < st.nattrib && !skinned; i++) skinned = vkey.attr_kind[i] == 1 || vkey.attr_kind[i] == 2;
        // (MUA3) effects aren't characters: their particle and ribbon layouts have integer attributes too (RGBA8UI,
        // RGBA16I), so Star-Lord's shot and debris effects had their textures upscaled. A blended draw never asks.
        bool fx = (st.color_state[0] & 1) != 0;
        if (fx) skinned = false;
        extern _Atomic int g_tex_report;
        static uint64_t fseen[96]; static int nf, farmed;
        if (atomic_load(&g_tex_report) != 1) farmed = 0;
        else if (fx) {  // (after an F3 screenshot: each effect shader of the next frame, once)
            if (!farmed) { farmed = 1; nf = 0; LOG("[fxrep] ===== blended draws of the frame after the screenshot =====\n"); }
            int k = 0; while (k < nf && fseen[k] != g_cur_fs_hash) k++;
            if (k == nf && nf < 96) {
                fseen[nf++] = g_cur_fs_hash;
                uint64_t pv = pr->prep_vh ? pr->prep_vh : shader_stage_hash(&st.program->stages[0]);
                uint64_t pf = pr->prep_fh ? pr->prep_fh : shader_stage_hash(&st.program->stages[1]);
                char am[120]; int n = 0; am[0] = 0;
                for (int i = 0; i < st.nattrib && i < 16 && n < 110; i++) n += snprintf(am + n, sizeof am - n, " %x", st.attrib[i] & 0xFF);
                LOG("[fxrep] fs %016llx code vs %016llx fs %016llx mode %u blend %u,%u,%u,%u,%u,%u attributes%s\n",
                    (unsigned long long)g_cur_fs_hash, (unsigned long long)pv, (unsigned long long)pf, (unsigned)r->x[0],
                    st.blend[0][1], st.blend[0][2], st.blend[0][3], st.blend[0][4], st.blend[0][5], st.blend[0][6], am);
                if (r->x[0] == 5) {  // strips: the vertex data as the GPU will read it (first, count, instances; stream 0 decoded)
                    uint32_t first = indexed ? 0 : (uint32_t)r->x[1], cnt = (uint32_t)r->x[2];
                    LOG("[fxrep]   %s draw: first %u count %u instances %u base %u; streams 0 %llx+%llu stride %u, 1 %llx+%llu stride %u\n",
                        indexed ? "indexed" : "plain", first, cnt, (unsigned)(indexed ? r->x[6] : r->x[4]), (unsigned)(indexed ? r->x[5] : r->x[3]),
                        (unsigned long long)st.vbuf[0].addr, (unsigned long long)st.vbuf[0].size, st.stream[0][0],
                        (unsigned long long)st.vbuf[1].addr, (unsigned long long)st.vbuf[1].size, st.stream[1][0]);
                    if (indexed && r->x[3]) {
                        const uint16_t *ix = (const uint16_t *)swr_las_pointer(r->x[3]);
                        char il[200]; int m = 0; il[0] = 0;
                        for (uint32_t q = 0; q < cnt && q < 24 && m < 190; q++) m += snprintf(il + m, sizeof il - m, " %u", (unsigned)(r->x[1] == 1 ? ix[q] : ((const uint32_t *)ix)[q]));
                        LOG("[fxrep]   indices (type %u, restart %d %#x):%s\n", (unsigned)r->x[1], st.prim_restart, st.restart_index, il);
                    }
                    for (int s = 0; s < 2; s++) {
                        uint32_t sd = st.stream[s][0];
                        if (!st.vbuf[s].addr || !sd || sd > 256) continue;
                        const uint8_t *base = (const uint8_t *)swr_las_pointer(st.vbuf[s].addr);
                        uint32_t nv = s == 0 ? (cnt < 12 ? cnt : 12) + first : 2;
                        for (uint32_t v = s == 0 ? first : 0; v < nv && (uint64_t)(v + 1) * sd <= st.vbuf[s].size; v++) {
                            char ln[600]; int m = 0; ln[0] = 0;
                            for (int a = 0; a < st.nattrib && a < 16 && m < 560; a++) {
                                uint32_t at = st.attrib[a], f = at & 0xFF, as = (at >> 8) & 0x1F, ao = at >> 13;
                                if ((int)as != s || !f || ao + 16 > sd + 16) continue;
                                const uint8_t *p = base + (uint64_t)v * sd + ao;
                                if (f == 0x29 || f == 0x11) {
                                    int nc = f == 0x29 ? 4 : 2;
                                    m += snprintf(ln + m, sizeof ln - m, " a%d(", a);
                                    for (int k = 0; k < nc; k++) { uint16_t hv; memcpy(&hv, p + 2 * k, 2); m += snprintf(ln + m, sizeof ln - m, "%s%.4g", k ? "," : "", unpack_half(hv)); }
                                    m += snprintf(ln + m, sizeof ln - m, ")");
                                } else if (f == 0x2e) { float fv[4]; memcpy(fv, p, 16); m += snprintf(ln + m, sizeof ln - m, " a%d(%.4g,%.4g,%.4g,%.4g)", a, fv[0], fv[1], fv[2], fv[3]); }
                                else if (f == 0x2d) { int16_t iv[4]; memcpy(iv, p, 8); m += snprintf(ln + m, sizeof ln - m, " a%d(%d,%d,%d,%d)", a, iv[0], iv[1], iv[2], iv[3]); }
                                else if (f == 0x25) m += snprintf(ln + m, sizeof ln - m, " a%d(%u,%u,%u,%u)", a, p[0], p[1], p[2], p[3]);
                            }
                            LOG("[fxrep]   s%d v%u:%s\n", s, v, ln);
                        }
                    }
                }
                for (int i = 0; i < pr->fi->ntex; i++) {
                    ShaderTexture *stx = &pr->fi->tex[i];
                    int slot = ((int)stx->handle_offset - 0x20) / 8;
                    uint64_t h = slot >= 0 && slot < 32 ? st.tex[1][slot] : 0;
                    NvnTexture *t = shader_texture_object(1, stx);
                    NvnSamplerDesc *sd = h && st.spool && ((h >> 20) & 0xFFF) < (uint64_t)st.spool->count
                                         ? &((NvnSamplerDesc *)st.spool->entries)[(h >> 20) & 0xFFF] : NULL;
                    TexBackend *tb = t ? t->backend : NULL;
                    LOG("[fxrep]   t%d type %d: %ux%u format %#x target %u levels %u up %d | wrap %u,%u min %u mag %u lod %.2f..%.3g bias %.2f\n", i,
                        stx->type, t ? t->width : 0, t ? t->height : 0, t ? t->format : 0, t ? t->target : 0, t ? t->levels : 0,
                        tb ? tb->up_state : -1, sd ? sd->wrap[0] : 0, sd ? sd->wrap[1] : 0, sd ? sd->min_filter : 0, sd ? sd->mag_filter : 0,
                        sd ? sd->lod_min : 0, sd ? sd->lod_max : 0, sd ? sd->lod_bias : 0);
                }
            }
        }
        if (fx) fx_outlier_scan(pr, r, indexed);
        {   // (diagnostics, a few lines a run) draws with large block-compressed textures: what they look like
            static uint64_t told[12]; static int ntold;
            if (ntold < 12 && pr->fi->ntex) {
                NvnTexture *t0 = shader_texture_object(1, &pr->fi->tex[0]);
                if (t0 && t0->format >= 0x41 && t0->format <= 0x48 && t0->width >= 512) {
                    int k = 0; while (k < ntold && told[k] != g_cur_fs_hash) k++;
                    if (k == ntold) {
                        told[ntold++] = g_cur_fs_hash;
                        char fm[100]; int n = 0; fm[0] = 0;
                        for (int i = 0; i < st.nattrib && i < 16 && n < 90; i++) n += snprintf(fm + n, sizeof fm - n, " %x", st.attrib[i] & 0xFF);
                        LOG("[tex] upscale check: fs %016llx skinned %d (cbuf_dynamic %#x, gmem %d) attributes%s\n", (unsigned long long)g_cur_fs_hash,
                            skinned, pr->vi->cbuf_dynamic, pr->vi->uses_gmem, fm);
                    }
                }
            }
        }
        if (skinned) {
            extern void vk_tex_upscale_want(NvnTexture *t);
            for (int i = 0; i < pr->fi->ntex; i++) vk_tex_upscale_want(shader_texture_object(1, &pr->fi->tex[i]));
        }
    }
    alias_draw_check();
    resolve_feedback(pr);
    snap_reason = "draw-depthwrite";
    if (st.rt.depth && st.ds[0] && st.ds[1]) snapshots_invalidate(st.rt.depth);
    snap_reason = "draw-colorwrite";
    for (int i = 0; i < st.rt.ncolor; i++)
        if (st.rt.color[i] && ((st.channel_mask >> (i * 4)) & 0xF)) snapshots_invalidate(st.rt.color[i]);
    begin_pass();
    VkCommandBuffer cb = vk_cmd();

    uint32_t mode = (uint32_t)r->x[0];
    VkPrimitiveTopology topo;
    uint8_t cls;
    bool native = topology(mode, &topo, &cls);
    if (!native && mode != 6 && mode != 7 && mode != 9) { SKIP(SK_TOPOLOGY); return; }

    uint64_t prof_tk_ = prof ? SDL_GetTicksNS() : 0;
    if (prof) prof_pre += prof_tk_ - prof_tp_;
    // ---- pipeline
    uint32_t rt_fmt[8] = {0};
    for (int i = 0; i < st.rt.ncolor && i < 8; i++) rt_fmt[i] = st.rt.color[i] ? st.rt.color[i]->format : 0;
    const PipeIn in = {st.attrib, st.nattrib, (const uint32_t (*)[2])st.stream, st.nstream, rt_fmt, st.channel_mask,
                       st.color_state[0], (const uint8_t (*)[8])st.blend, st.ms[0xC] != 0, cls, st.poly[2] != 1};
    bool memo_on = key_memo_on();
    if (memo_on && !pr->pmemo) pr->pmemo = calloc(1, sizeof *pr->pmemo);
    struct PipeMemo *pm = memo_on ? pr->pmemo : NULL;
    int nat = st.nattrib < 0 ? 0 : st.nattrib > 16 ? 16 : st.nattrib, nst = st.nstream < 0 ? 0 : st.nstream > 16 ? 16 : st.nstream;
    uint32_t npc = pass_ncolor < 8 ? pass_ncolor : 8;
    prof_key_draws++;
    PipeKey k;
    VtxLayout vl;  // the draw's vertex layout (on a memo hit: the memo's, made from the same inputs)
    Pipe *pp;
    if (pm && pm->pp && pm->gen == key_gen && pm->ncolor == pass_ncolor && pm->samples == pass_samples && pm->depth == pass_depth &&
        pm->stencil == pass_stencil && pm->nattrib == st.nattrib && pm->nstream == st.nstream && pm->channel_mask == in.channel_mask &&
        pm->blend_on == in.blend_on && pm->a2c == in.a2c && pm->cls == in.topo_class && pm->poly_fill == in.poly_fill &&
        !memcmp(pm->color, pass_color, npc * sizeof pass_color[0]) && !memcmp(pm->rt_fmt, rt_fmt, sizeof rt_fmt) &&
        !memcmp(pm->attrib, st.attrib, (size_t)nat * 4) && !memcmp(pm->stream, st.stream, (size_t)nst * 8) &&
        !memcmp(pm->blend, st.blend, sizeof pm->blend)) {
        prof_pipe_memo++;
        pp = pm->pp;
        vl = pm->vl;  // (the key leaves the layout out with dynamic vertex input: kept with the memo)
    } else {
        pipe_key_fill(&k, pr, &in, pass_color, pass_ncolor, pass_depth, pass_stencil, pass_samples, &vl);
        uint64_t ph = hash_words(0xcbf29ce484222325ull, &k, sizeof k);
        if (!ph) ph = 1;
        uint32_t pslot = (uint32_t)(ph ^ (ph >> 29)) & (PIPE_TAB - 1);
        while (pipe_tab[pslot].key && pipe_tab[pslot].key != ph) pslot = (pslot + 1) & (PIPE_TAB - 1);
        pp = pipe_tab[pslot].pipe;
        if (!pp) {
            if (shader_rec_recording()) {
                extern void swr_prep_blob(const NvnShaderStage *s);
                ShaderRec rec;
                rec_from_state(&rec, vkey.flip_x, mode);
                rec.gs = st.program->stage_mask & 4 ? shader_stage_hash(&st.program->stages[2]) : 0;
                rec.bt[0][0] = vkey.buffer_targets; rec.bt[0][1] = vkey.buffer_uint; rec.bt[0][2] = vkey.buffer_sint;
                rec.bt[1][0] = fkey.buffer_targets; rec.bt[1][1] = fkey.buffer_uint; rec.bt[1][2] = fkey.buffer_sint;
                if (rec.vs && rec.fs && (rec.gs || !(st.program->stage_mask & 4))) {
                    swr_prep_blob(&st.program->stages[0]);
                    swr_prep_blob(&st.program->stages[1]);
                    if (rec.gs) swr_prep_blob(&st.program->stages[2]);
                    shader_rec_note(&rec);
                }
            }
            pp = prep_pipes_n ? PREP_GET(prep_pipes, ph) : NULL;  // prepared before the game
            if (pp && memcmp(&pp->k, &k, sizeof k)) pp = NULL;
            if (!pp) {
                uint64_t vh = shader_stage_hash(&st.program->stages[0]), fh = shader_stage_hash(&st.program->stages[1]);
                shader_first_visit("pipeline", vh, fh, ph);
                if (prep_check_on()) {
                    ShaderRec rec;
                    rec_from_state(&rec, vkey.flip_x, mode);
                    prep_check(&k, vh, fh, &rec);
                }
                pp = calloc(1, sizeof *pp);
                pp->k = k;
                run_job(build_pipeline_play, pp);
            }
            pipe_tab[pslot].key = ph;
            pipe_tab[pslot].pipe = pp;
        }
        if (pm) {
            pm->gen = key_gen; pm->ncolor = pass_ncolor; pm->samples = pass_samples; pm->depth = pass_depth; pm->stencil = pass_stencil;
            pm->nattrib = st.nattrib; pm->nstream = st.nstream; pm->channel_mask = in.channel_mask; pm->blend_on = in.blend_on;
            pm->a2c = in.a2c; pm->cls = in.topo_class; pm->poly_fill = in.poly_fill;
            memcpy(pm->color, pass_color, sizeof pm->color); memcpy(pm->rt_fmt, rt_fmt, sizeof pm->rt_fmt);
            memcpy(pm->attrib, st.attrib, sizeof pm->attrib); memcpy(pm->stream, st.stream, sizeof pm->stream);
            memcpy(pm->blend, st.blend, sizeof pm->blend);
            pm->pp = pp;
            pm->vl = vl;
        }
    }
    {   // a pipeline still building: the draw is skipped (as on Metal), unless the recorder waits for it at the bind
        // (LARECOMP_VK_RECORDER_WAIT_PIPES=1, record.c: pipe_resolve); one that failed is always skipped
        int ps = atomic_load(&pp->state);
        if (ps == 2) { SKIP(SK_PIPE_FAILED); return; }
        if (ps != 1 && !rec_wait_pipes()) { SKIP(SK_PIPE_BUILDING); return; }
    }
    ss_enabled();
    if (ss_need(SS_PIPE, ss.pipe == pp)) { ss.pipe = pp; rec_CmdBindPipelineObj(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, pp); }
    if (g_vk.vids && ss_need(SS_VI, !memcmp(&ss.vi, &vl, sizeof vl))) { ss.vi = vl; set_vertex_input(cb, &vl); }
    uint64_t prof_td_ = prof ? SDL_GetTicksNS() : 0;
    if (prof) prof_key += prof_td_ - prof_tk_;

    // ---- depth / stencil (dynamic)
    static int nodt = -1;
    if (nodt < 0) nodt = getenv("LARECOMP_NO_DEPTH_TEST") != NULL;
    bool dt = st.ds[0] && !nodt && pass_depth;
    if (ss_need(SS_DT, ss.dt == (VkBool32)dt)) { ss.dt = dt; rec_CmdSetDepthTestEnable(cb, dt); }
    VkBool32 dw = dt && st.ds[1];
    if (ss_need(SS_DW, ss.dw == dw)) { ss.dw = dw; rec_CmdSetDepthWriteEnable(cb, dw); }
    if (dw || (st.ds[3] && pass_stencil && ((st.stencil_mask[0] | st.stencil_mask[1]) & 0xFF))) depth_read_safe = NULL;
    VkCompareOp dop = dt ? compare_fn(st.ds[2]) : VK_COMPARE_OP_ALWAYS;
    // EQUAL against a depth pre-pass written by a different vertex shader (foliage, trees) needs both shaders to land
    // on identical depths. They do since the translator stopped using unpackHalf2x16 (NVIDIA ran the half math after
    // it in fp16, differently per shader: black slashes in foliage). LARECOMP_VK_EQUAL_TOL=1 brings back the old
    // workaround: LESS_OR_EQUAL with a few ulps of bias towards the camera, which also let walls paint over the
    // plants stuck flat on them (beach) - so it is off.
    static int tol = -1;
    if (tol < 0) tol = getenv("LARECOMP_VK_EQUAL_TOL") != NULL;
    bool equal_tol = dop == VK_COMPARE_OP_EQUAL && tol;
    if (equal_tol) dop = VK_COMPARE_OP_LESS_OR_EQUAL;
    if (ss_need(SS_DOP, ss.dop == dop)) { ss.dop = dop; rec_CmdSetDepthCompareOp(cb, dop); }
    bool sten = st.ds[3] && pass_stencil;
    if (ss_need(SS_STEN, ss.sten == (VkBool32)sten)) { ss.sten = sten; rec_CmdSetStencilTestEnable(cb, sten); }
    if (sten) {
        uint32_t ops = st.ds[5] | st.ds[6] << 8 | st.ds[7] << 16;
        for (int f = 0; f < 2; f++) {
            uint32_t o = f ? ops >> 12 : ops;
            VkStencilFaceFlags face = f ? VK_STENCIL_FACE_BACK_BIT : VK_STENCIL_FACE_FRONT_BIT;
            uint32_t v[7] = {stencil_op(o & 0xF), stencil_op((o >> 8) & 0xF), stencil_op((o >> 4) & 0xF),
                             compare_fn(f ? st.ds[4] >> 4 : st.ds[4] & 0xF), st.stencil_vmask[f] & 0xFF, st.stencil_mask[f] & 0xFF,
                             st.stencil_ref[f]};
            if (!ss_need(f ? SS_SFACE1 : SS_SFACE0, !memcmp(v, ss.sface[f], sizeof v))) continue;
            memcpy(ss.sface[f], v, sizeof v);
            rec_CmdSetStencilOp(cb, face, (VkStencilOp)v[0], (VkStencilOp)v[1], (VkStencilOp)v[2], (VkCompareOp)v[3]);
            rec_CmdSetStencilCompareMask(cb, face, v[4]);
            rec_CmdSetStencilWriteMask(cb, face, v[5]);
            rec_CmdSetStencilReference(cb, face, v[6]);
        }
    }
    if (ss_need(SS_BC, !memcmp(ss.bc, st.blend_color, sizeof ss.bc))) { memcpy(ss.bc, st.blend_color, sizeof ss.bc); rec_CmdSetBlendConstants(cb, st.blend_color); }

    // ---- rasterizer
    uint8_t cull = st.poly[0];
    if (vkey.flip_x) cull = 0;  // (mirror mode's composite: one full-screen quad, either winding)
    VkCullModeFlags cm = cull == 1 ? VK_CULL_MODE_FRONT_BIT : cull == 2 ? VK_CULL_MODE_BACK_BIT : VK_CULL_MODE_NONE;
    if (ss_need(SS_CULL, ss.cull == cm)) { ss.cull = cm; rec_CmdSetCullMode(cb, cm); }
    bool ccw = st.poly[1] == 1;
    static int flipw = -1;  // LARECOMP_VK_FLIP_WINDING: invert the front-face mapping (A/B against Metal)
    if (flipw < 0) flipw = getenv("LARECOMP_VK_FLIP_WINDING") != NULL;
    bool front_ccw = (ccw != vkey.flip_y) != (flipw != 0);
    VkFrontFace ff = front_ccw ? VK_FRONT_FACE_COUNTER_CLOCKWISE : VK_FRONT_FACE_CLOCKWISE;
    if (ss_need(SS_FF, ss.ff == ff)) { ss.ff = ff; rec_CmdSetFrontFace(cb, ff); }
    VkPrimitiveTopology tp = native ? topo : VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
    if (ss_need(SS_TOPO, ss.topo == tp)) { ss.topo = tp; rec_CmdSetPrimitiveTopology(cb, tp); }
    VkBool32 pre = st.prim_restart && native && (mode == 3 || mode == 5);
    if (ss_need(SS_PRE, ss.pre == pre)) { ss.pre = pre; rec_CmdSetPrimitiveRestartEnable(cb, pre); }
    {
        float f[3] = {0, 0, 0};
        static int off = -1;
        if (off < 0) off = getenv("LARECOMP_NO_DEPTH_BIAS") != NULL;
        bool on = (st.poly[3] & 4) && !off;
        if (on) memcpy(f, st.poly_offset, sizeof f);
        if (equal_tol) { f[1] -= 8; on = true; }  // (see the EQUAL comment above: a few depth ulps nearer)
        if (ss_need(SS_DBE, ss.dbe == (VkBool32)on)) { ss.dbe = on; rec_CmdSetDepthBiasEnable(cb, on); }
        if (ss_need(SS_DB, !memcmp(ss.db, f, sizeof f))) { memcpy(ss.db, f, sizeof f); rec_CmdSetDepthBias(cb, f[1], f[2], f[0]); }
    }

    // ---- textures first (their scales feed the widescreen decision and the rscale table), then the viewport
    float *vp = st.viewport[0];
    float zn = st.depth_range[0][0], zf = st.depth_range[0][1];
    vp_sx = pass_sx; vp_sy = pass_sy; vp_ox = 0; vp_oy = 0;
    // The hooks below look for known textures (texpatch ids, TexBackend.tp > 0) among the fragment textures: one pass
    // finds the texture objects and whether any is known; the loops only run when one is (most draws have none).
    // LARECOMP_VK_NO_HOOK_PASS=1: every loop looks its textures up, as before.
    static int hook_pass = -1;
    if (hook_pass < 0) hook_pass = getenv("LARECOMP_VK_NO_HOOK_PASS") == NULL;
    NvnTexture *ftex[64];
    bool fknown = true;
    if (hook_pass) {
        fknown = false;
        for (int i = 0; i < pr->fi->ntex; i++) {
            ftex[i] = shader_texture_object(1, &pr->fi->tex[i]);
            const TexBackend *b = ftex[i] ? (const TexBackend *)ftex[i]->backend : NULL;
            if (b && b->tp > 0) fknown = true;
        }
        prof_hook_draws++;
        if (fknown) prof_hook_known++;
    }
#define FTEX(i) (hook_pass ? ftex[i] : shader_texture_object(1, &pr->fi->tex[i]))
    {   // the Items page's cursor brackets while the cursor is on the companion card (runtime/hle/pets.c)
        extern bool pets_hide_item_cursor(void);
        extern bool texpatch_is_item_cursor(int id);
        if (pets_hide_item_cursor() && fknown)
            for (int i = 0; i < pr->fi->ntex; i++) {
                NvnTexture *t = FTEX(i);
                const TexBackend *b = t ? (const TexBackend *)t->backend : NULL;
                if (b && b->tp > 0 && texpatch_is_item_cursor(b->tp - 1)) { SKIP(SK_HIDDEN); return; }
            }
    }
    float tint[RECOLOUR_TINT_FLOATS] = {0};
    int recol[2] = {0, 0};  // Cosmetics recolour textures' classes (runtime/nvn/recolour.c)
    if (pr->fi->uses_tint) {
        for (int i = 0; i < pr->fi->ntex && fknown; i++) {
            NvnTexture *t = FTEX(i);
            const TexBackend *b = t ? (const TexBackend *)t->backend : NULL;
            if (b && b->tp > 0) recolour_add(recol, recolour_class_of(b->tp - 1));
        }
        recolour_tint_draw(recol, tint);  // (the highlights below win)
        extern bool pot_tint(const float *m, float tint[8], uint64_t mesh);
        extern bool pot_glow_active(void);
        // (uniform buffer 2 = the model matrix, hardware cbuf 5 - only when the vertex shader reads it: a binding left
        // from an earlier draw is another object's matrix)
        if (((pr->vi->cbuf_mask >> 5) & 1) && st.ubuf[0][2].addr && st.ubuf[0][2].size >= 48 && pot_glow_active())
            pot_tint((const float *)swr_las_pointer(st.ubuf[0][2].addr), tint, st.vbuf[0].addr);
        // the gold Escape Bottle (runtime/hle/escape.c): draws sampling the bottle's item icon / model map
        // and the HUD hearts (heart colour, Cosmetics tab)
        extern int texpatch_bottle_kind(int id);
        extern int texpatch_heart_kind(int id);
        extern void texpatch_heart_tint(int kind, float tint[8]);
        int bottle = 0, heart = 0;
        for (int i = 0; i < pr->fi->ntex && fknown; i++) {
            NvnTexture *t = FTEX(i);
            const TexBackend *b = t ? (const TexBackend *)t->backend : NULL;
            if (b && b->tp > 0 && !bottle) bottle = texpatch_bottle_kind(b->tp - 1);
            if (b && b->tp > 0 && !heart) heart = texpatch_heart_kind(b->tp - 1);
        }
        if (heart) texpatch_heart_tint(heart, tint);
        if (bottle) {
            extern void escape_bottle_tint(int kind, const float *ui, uint32_t ui_size, float tint[8]);
            int u = bottle == 3 || bottle == 6 ? 3 : 0;  // (fairy / Piece of Power models: their bone matrices - souls.c, triforce.c)
            escape_bottle_tint(bottle, (const float *)swr_las_pointer(st.ubuf[0][u].addr), (uint32_t)st.ubuf[0][u].size, tint);
        }
    }
    {   // (SwitchRecomp) the alpha test for the fragment shader (translate.c: tint buffer [16] function, [17] reference)
        uint8_t af = st.color_state[2];
        tint[16] = af; tint[17] = st.alpha_ref;
        static uint16_t told;  // (one line per function seen)
        if (af && af != 8 && af < 16 && !(told & (1u << af))) {
            told |= 1u << af;
            LOG("[vk] alpha test: function %u, reference %g (fs %s)\n", af, st.alpha_ref,
                pr->fi->uses_tint ? "applies it" : "has no colour 0 rgb: not applied");
        }
    }
    // fragment textures are bound before deciding the viewport (tex_sc / tex_wh), rscale depends on the decision:
    // build the vertex set now and the fragment set after the decision (stage_set fills tex_sc for stage 1).
    if (prof) prof_dyn += SDL_GetTicksNS() - prof_td_;
    PROF_T0();
    uint32_t dyn[2 * MAX_BIND], ndyn = 0;  // (set reuse: the sets' dynamic offsets, vertex then fragment)
    VkDescriptorSet vset = stage_set(pr, pr->set_layout[0], 0, 0, pr->vi, NULL, NULL, 0, 0, 0, NULL, dyn, &ndyn);
    PROF_ADD(prof_sets);
    VkDescriptorImageInfo fii[64];
    uint64_t prof_tx_ = prof ? SDL_GetTicksNS() : 0;
    for (int i = 0; i < pr->fi->ntex && i < 64; i++) {
        float sc[2], fr[2]; uint32_t wh[2];
        texture_info(1, pr->fi, i, &fii[i], sc, wh, fr);
        tex_sc[1][i][0] = sc[0]; tex_sc[1][i][1] = sc[1]; tex_wh[1][i][0] = wh[0]; tex_wh[1][i][1] = wh[1];
        tex_fr[1][i][0] = fr[0]; tex_fr[1][i][1] = fr[1];
        // the Hint Sheet (runtime/hle/hint_sheet.c): the dungeon map's icon in place of the first bottle's
        // (tp read after texture_info: its upload check may have identified the texture just now)
        NvnTexture *t = FTEX(i);
        const TexBackend *b = t ? (const TexBackend *)t->backend : NULL;
        extern int texpatch_bottle_kind(int id);
        if (b && b->tp > 0 && texpatch_bottle_kind(b->tp - 1) == 1) {
            extern bool hint_sheet_icon_draw(const float *ui, uint32_t ui_size);
            extern NvnTexture *texpatch_hint_icon(void);
            NvnTexture *ht;
            if (hint_sheet_icon_draw((const float *)swr_las_pointer(st.ubuf[0][0].addr), (uint32_t)st.ubuf[0][0].size) &&
                (ht = texpatch_hint_icon())) {
                static NvnTextureView none;
                fii[i].imageView = vk_view(ht, &none, false, false, pr->fi->tex[i].type);
            }
        }
    }
#undef FTEX
    if (prof) prof_tex += SDL_GetTicksNS() - prof_tx_;
    if (fabsf(pass_sx - pass_sy) > 0.01f * pass_sy && st.rt.ncolor && renderer_texture_presented(st.rt.color[0])) {
        // Draws into the swapchain image (see renderer.m): composites fill the window, UI goes in a centred 16:9 box.
        bool reads_scene = false;
        for (int i = 0; i < pr->fi->ntex && i < 64; i++)
            if ((tex_sc[1][i][0] != 1 || tex_sc[1][i][1] != 1) && tex_wh[1][i][0] == st.rt.color[0]->width &&
                tex_wh[1][i][1] == st.rt.color[0]->height)
                reads_scene = true;
        bool fullscreen_quad = r->x[2] <= 6 && st.viewport[0][0] == 0 && st.viewport[0][1] == 0 &&
                               st.viewport[0][2] >= st.rt.color[0]->width && st.viewport[0][3] >= st.rt.color[0]->height;
        extern bool widescreen_ui_pane_partial(const float *u, uint64_t size);  // (a smaller layout pane: boxed UI)
        bool fullscreen_fill = pr->fi->ntex == 0 && fullscreen_quad &&
                               !widescreen_ui_pane_partial((const float *)swr_las_pointer(st.ubuf[0][0].addr), st.ubuf[0][0].size);
        if (fullscreen_quad && !reads_scene && pr->fi->ntex == 1 && (tex_sc[1][0][0] != 1 || tex_sc[1][0][1] != 1)) reads_scene = true;
        static uint64_t wide_frame = ~0ull;
        extern uint64_t renderer_exec_frame(void);  // (the frame being translated)
        if (reads_scene) wide_frame = renderer_exec_frame();
        bool fade_fill = false;
        if (fullscreen_fill && st.ubuf[1][0].addr && st.ubuf[1][0].size >= 12) {
            const float *c = (const float *)swr_las_pointer(st.ubuf[1][0].addr);
            bool black = c[0] < 0.01f && c[1] < 0.01f && c[2] < 0.01f, white = c[0] > 0.99f && c[1] > 0.99f && c[2] > 0.99f;
            fade_fill = black || white;
        }
        bool composite = reads_scene || fade_fill || (fullscreen_fill && wide_frame == renderer_exec_frame());
        if (!composite) wide_frame = ~0ull;
        if (!composite) {
            int pw, ph;
            pass_size(&pw, &ph);
            float u = fminf(pass_sx, pass_sy);
            vp_sx = vp_sy = u;
            vp_ox = (pw - st.rt.color[0]->width * u) * 0.5f;
            vp_oy = (ph - st.rt.color[0]->height * u) * 0.5f;
        }
    }
    {   // camera-attached effects sized for 16:9 are widened with the view (runtime/hle/widescreen.c)
        extern float widescreen_effect_stretch(uint64_t fs_hash);
        float k = widescreen_effect_stretch(g_cur_fs_hash);
        float vx = vp[0] * vp_sx + vp_ox, vw = vp[2] * vp_sx;
        if (k > 1.0f) { vx -= vw * (k - 1) / 2; vw *= k; }
        set_viewport(vx, vp[1] * vp_sy + vp_oy, vw, vp[3] * vp_sy, zn, zf);
        if (g_debug_frame) {
            VkRect2D sr = scissor_rect();
            LOG("[draw]   vp %.2f %.2f %.2f %.2f (stretch %.3f, fs hash %016llx) scissor %d %d %u %u | guest sc %d %d %d %d | pass %ux%u s %.4f %.4f\n",
                vx, vp[1] * vp_sy + vp_oy, vw, vp[3] * vp_sy, k, (unsigned long long)g_cur_fs_hash, sr.offset.x, sr.offset.y,
                sr.extent.width, sr.extent.height, st.scissor[0][0], st.scissor[0][1], st.scissor[0][2], st.scissor[0][3], pass_w, pass_h,
                vp_sx, vp_sy);
        }
    }
    apply_scissor();
    float rs0[4] = {vp_sx, vp_sy, vp_ox, vp_oy};
    uint64_t prof_t1_ = prof ? SDL_GetTicksNS() : 0;
    VkDescriptorSet fset = stage_set(pr, pr->set_layout[1], 1, 1, pr->fi, rs0, tint, 0, 0, 0, fii, dyn, &ndyn);
    if (prof) prof_sets += SDL_GetTicksNS() - prof_t1_;
    VkDescriptorSet sets[2] = {vset, fset};
    rec_CmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, pr->layout, 0, 2, sets, ndyn, ndyn ? dyn : NULL);
    g_draw_stores = pr->vi->uses_gmem_store || pr->fi->uses_gmem_store;  // (a storing draw reads no kept copy)
    keep_log_draw(pr->vi, pr->fi, g_draw_stores);
    if (gc_shift && (pr->vi->uses_gmem || pr->fi->uses_gmem))
        gmem_chunk_bind(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, pr->layout, GMEM_CHUNK_SET(STAGE_FRAGMENT),
                        (pr->vi->uses_gmem ? 1u << STAGE_VERTEX : 0) | (pr->fi->uses_gmem ? 1u << STAGE_FRAGMENT : 0));
    g_draw_stores = false;
    if (pr->vi->uses_gmem_store) vc_mark_sbufs(0);
    if (pr->fi->uses_gmem_store) vc_mark_sbufs(1);
    if (pr->gs) {  // SwitchRecomp: the geometry stage's set
        static ShaderInfo gs_none;
        VkDescriptorSet gset = stage_set(pr, pr->set_layout[3], 3, 2, &gs_none, NULL, NULL, 0, 0, 0, NULL, NULL, NULL);
        rec_CmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, pr->layout, 3, 1, &gset, 0, NULL);
        g_gs_dirty = g_gs_dirty || !g_ind_buf;  // (an indirect draw's own culling stage isn't what its arguments wait for)
        { static uint64_t nd, ni; if (g_ind_buf) ni++; else nd++; static int nl_; if ((nd + ni) % 200000 == 0 && nl_++ < 6) LOG("[gs] draws through the stage: %llu direct, %llu indirect\n", (unsigned long long)nd, (unsigned long long)ni); }
    }

    uint64_t prof_t2_ = prof ? SDL_GetTicksNS() : 0;
    // ---- indices (copied; the largest index bounds the vertex data copied below)
    uint32_t first = 0, count = (uint32_t)r->x[2], inst, base_inst, max_index = 0;
    int32_t base_vertex = 0;
    VkSpan ib = {0};
    VkIndexType itype_vk = VK_INDEX_TYPE_UINT32;
    uint32_t icount = 0;
    bool use_index = indexed || !native;
    const void *scan_src = NULL;  // deferred index scan (direct index buffer)
    uint32_t scan_isz = 0, scan_restart = 0;
    if (!indexed) {
        first = (uint32_t)r->x[1]; base_inst = (uint32_t)r->x[3]; inst = (uint32_t)r->x[4] ? (uint32_t)r->x[4] : 1;
        max_index = first + count;
        if (!native) {
            uint32_t *e = expand_indices(mode, count, NULL, 0, first, &icount);
            ib = vk_transient_copy(e, (uint64_t)icount * 4 + 4, 4);
            free(e);
        }
    } else {
        uint32_t itype = (uint32_t)r->x[1];
        uint64_t iaddr = r->x[3];
        base_vertex = (int32_t)r->x[4];
        base_inst = (uint32_t)r->x[5];
        inst = (uint32_t)r->x[6] ? (uint32_t)r->x[6] : 1;
        const void *src = swr_las_pointer(iaddr);
        uint32_t restart = st.prim_restart ? st.restart_index : 0xFFFFFFFFu;
        // (SwitchRecomp) NVN restarts strips at any index the game picks; Vulkan only at all ones (0xFFFF / 0xFFFFFFFF).
        // Another restart index joined MUA3's effect ribbons (Star-Lord's shots: long yellow wedges between sparks):
        // copy the list with the game's restart index written as all ones.
        uint32_t ones = itype == 1 ? 0xFFFFu : 0xFFFFFFFFu;
        bool remap = native && itype != 0 && st.prim_restart && (mode == 3 || mode == 5) && restart != ones && !g_ind_buf;
        if (native && itype != 0 && st.prim_restart && (mode == 3 || mode == 5)) {
            static int nlog;
            if (nlog < 4 && (restart != ones || g_ind_buf)) {
                nlog++;
                LOG("[vk] strip restart index %#x with %d-bit indices%s\n", restart, itype == 1 ? 16 : 32,
                    g_ind_buf ? " (indirect: not rewritten)" : ": rewritten as all ones");
            }
        }
        if (remap) {
            uint32_t isz = itype == 1 ? 2 : 4;
            itype_vk = itype == 1 ? VK_INDEX_TYPE_UINT16 : VK_INDEX_TYPE_UINT32;
            icount = count;
            ib = vk_transient((uint64_t)count * isz + 4, 4);
            if (isz == 2) {
                const uint16_t *s = src; uint16_t *w = ib.ptr;
                for (uint32_t i = 0; i < count; i++) {
                    if (s[i] == (uint16_t)restart && (restart >> 16) == 0) { w[i] = 0xFFFF; continue; }
                    w[i] = s[i];
                    if (s[i] > max_index && s[i] != 0xFFFF) max_index = s[i];
                }
            } else {
                const uint32_t *s = src; uint32_t *w = ib.ptr;
                for (uint32_t i = 0; i < count; i++) {
                    if (s[i] == restart) { w[i] = 0xFFFFFFFFu; continue; }
                    w[i] = s[i];
                    if (s[i] > max_index && s[i] != 0xFFFFFFFFu) max_index = s[i];
                }
            }
        } else if (native && itype != 0) {
            uint32_t isz = itype == 1 ? 2 : 4;
            itype_vk = itype == 1 ? VK_INDEX_TYPE_UINT16 : VK_INDEX_TYPE_UINT32;
            icount = count;
            if (g_ind_buf) {  // (indirect: the count is the GPU's, the bound list as far as its chunk goes)
                uint64_t il = (1ull << gc_shift) - ((iaddr - HEAP_BASE) & ((1ull << gc_shift) - 1));
                icount = 1;
                max_index = 0x7FFFFFF;
                if (gsm_buf && gsm_has(iaddr)) { ib.buf = gsm_buf; ib.off = iaddr - gsm_base; }
                else if (!guest_direct(1, iaddr, il, &ib.buf, &ib.off)) { static int warned; if (warned++ < 8) LOG("[vk] indirect draw: index list %llx not in place\n", (unsigned long long)iaddr); return; }
            } else if (iaddr % isz == 0 && guest_direct(1, iaddr, (uint64_t)count * isz, &ib.buf, &ib.off)) {
                scan_src = src; scan_isz = isz; scan_restart = restart;  // max_index only if a stream gets copied
            } else {
                ib = vk_transient_copy(src, (uint64_t)count * isz + 4, 4);
                if (isz == 2) { const uint16_t *s = src; for (uint32_t i = 0; i < count; i++) if (s[i] > max_index && s[i] != (uint16_t)restart) max_index = s[i]; }
                else { const uint32_t *s = src; for (uint32_t i = 0; i < count; i++) if (s[i] > max_index && s[i] != restart) max_index = s[i]; }
            }
        } else if (native) {  // 8-bit indices: widen to 16
            ib = vk_transient((uint64_t)count * 2 + 4, 4);
            uint16_t *w = ib.ptr;
            const uint8_t *s = src;
            for (uint32_t i = 0; i < count; i++) { w[i] = s[i] == 0xFF && st.prim_restart ? 0xFFFF : s[i]; if (s[i] > max_index && w[i] != 0xFFFF) max_index = s[i]; }
            itype_vk = VK_INDEX_TYPE_UINT16;
            icount = count;
        } else {
            uint32_t *e = expand_indices(mode, count, src, (int)itype, 0, &icount);
            for (uint32_t i = 0; i < icount; i++) if (e[i] > max_index) max_index = e[i];
            ib = vk_transient_copy(e, (uint64_t)icount * 4 + 4, 4);
            free(e);
        }
        if (!scan_src) {
            max_index += 1;
            if (base_vertex > 0) max_index += (uint32_t)base_vertex;
        }
    }
    if (use_index && ss_need(SS_IB, ss.ib == ib.buf && ss.io == ib.off && ss.it == itype_vk)) {
        ss.ib = ib.buf; ss.io = ib.off; ss.it = itype_vk;
        rec_CmdBindIndexBuffer(cb, ib.buf, ib.off, itype_vk);
    }

    // ---- vertex streams: the range this draw can read, copied once per submission
    for (int s = 0; s < 17; s++) {
        if (!(vl.used_streams & (1u << s))) continue;
        VkSpan sp;
        if (s == ZERO_BINDING) {
            static const float zero[4] = {0, 0, 0, 1};
            sp = vk_transient_copy(zero, 16, 16);
        } else {

            Range v = st.vbuf[s];
            VkBuffer dbuf;
            VkDeviceSize doff;
            if (v.addr && v.size && guest_direct(0, v.addr, v.size, &dbuf, &doff)) {
                if (ss_on && (ss.vb_known >> s & 1) && ss.vb[s] == dbuf && ss.vo[s] == doff) continue;
                ss.vb[s] = dbuf; ss.vo[s] = doff; ss.vb_known |= 1u << s;
                rec_CmdBindVertexBuffers(cb, (uint32_t)s, 1, &dbuf, &doff);
                continue;
            }
            if (scan_src) {  // copying after all: the index scan bounds the copy
                if (scan_isz == 2) { const uint16_t *q = scan_src; for (uint32_t i = 0; i < icount; i++) if (q[i] > max_index && q[i] != (uint16_t)scan_restart) max_index = q[i]; }
                else { const uint32_t *q = scan_src; for (uint32_t i = 0; i < icount; i++) if (q[i] > max_index && q[i] != scan_restart) max_index = q[i]; }
                max_index += 1;
                if (base_vertex > 0) max_index += (uint32_t)base_vertex;
                scan_src = NULL;
            }
            uint64_t stride = vl.stride[s], need;
            if (!stride) need = 256;
            else if (vl.divisor[s]) need = ((uint64_t)base_inst + inst + vl.divisor[s] - 1) / vl.divisor[s] * stride + 256;
            else need = (uint64_t)max_index * stride + 256;
            if (v.size && need > v.size) need = v.size;
            if (!v.addr) { static const uint8_t zero[256]; sp = vk_transient_copy(zero, 256, 16); }
            else sp = guest_copy(v.addr, need ? need : 16);
        }
        VkDeviceSize off = sp.off;
        if (ss_on && (ss.vb_known >> s & 1) && ss.vb[s] == sp.buf && ss.vo[s] == off) continue;
        ss.vb[s] = sp.buf; ss.vo[s] = off; ss.vb_known |= 1u << s;
        rec_CmdBindVertexBuffers(cb, (uint32_t)s, 1, &sp.buf, &off);
    }

    if (prof) prof_vtx += SDL_GetTicksNS() - prof_t2_;
    // ---- draw
    // Instanced draws with item spots among their instances (bushsanity: bushes are drawn in batches, each instance's
    // model matrix in vertex storage buffer 0, indexed by instance id): drawn as runs of instances, gold runs tinted
    // (as renderer.m; gl_InstanceIndex includes the base instance, so a run [b + k, b + k + n) draws exactly those).
    // Only for a vertex shader that reads storage buffer 0 (its binding stays from the last draw that set it).
    enum { MAX_RUNS = 64 };
    uint32_t run_at[MAX_RUNS], run_n[MAX_RUNS];
    bool run_gold[MAX_RUNS];
    int nruns = 0;
    if (pr->fi->uses_tint && (pr->vi->ssbo_read & 1) && st.sbuf[0][0].addr) {
        extern bool pot_glow_active(void);
        extern bool pot_instance_gold(const float *m);
        uint64_t recs = st.sbuf[0][0].size / 64;
        if (pot_glow_active() && (uint64_t)base_inst + inst <= recs) {
            const float *m = (const float *)swr_las_pointer(st.sbuf[0][0].addr);
            for (uint32_t i = 0; i < inst; i++) {
                bool g = pot_instance_gold(m + (size_t)(base_inst + i) * 16);
                if (nruns && run_gold[nruns - 1] == g) { run_n[nruns - 1]++; continue; }
                if (nruns == MAX_RUNS) { nruns = 0; break; }  // (too fragmented: draw as is)
                run_at[nruns] = i; run_n[nruns] = 1; run_gold[nruns] = g; nruns++;
            }
            if (nruns == 1 && !run_gold[0]) nruns = 0;
        }
    }
    if (!nruns) { run_at[0] = 0; run_n[0] = inst; nruns = 1; run_gold[0] = false; }
    for (int ri = 0; ri < nruns; ri++) {
        if (nruns > 1 || run_gold[0]) {  // this run's tint: a fragment set of its own
            float rtint[RECOLOUR_TINT_FLOATS] = {0};
            extern void pot_gold_tint(float tint[8]);
            if (run_gold[ri]) pot_gold_tint(rtint);
            else recolour_tint_draw(recol, rtint);
            uint32_t rdyn[MAX_BIND], nrdyn = 0;
            VkDescriptorSet rset = stage_set(pr, pr->set_layout[1], 1, 1, pr->fi, rs0, rtint, 0, 0, 0, fii, rdyn, &nrdyn);
            rec_CmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, pr->layout, 1, 1, &rset, nrdyn, nrdyn ? rdyn : NULL);
        }
        if (!use_index) rec_CmdDraw(cb, count, run_n[ri], first, base_inst + run_at[ri]);
        else if (g_ind_buf) { extern void rec_CmdDrawIndexedIndirect(VkCommandBuffer, VkBuffer, VkDeviceSize); rec_CmdDrawIndexedIndirect(cb, g_ind_buf, g_ind_off); }
        else rec_CmdDrawIndexed(cb, icount, run_n[ri], 0, base_vertex, base_inst + run_at[ri]);
    }
    stat_draws++;
    cum_draws++;
    if (g_gpuprof_frame && gp_n && !gp_pend) {
        if (!gp_draws[gp_n - 1]) {  // first draw of the row: its fragment shader hash
            size_t l = strlen(gp_label[gp_n - 1]);
            snprintf(gp_label[gp_n - 1] + l, sizeof gp_label[0] - l, ", first fs %016llx", (unsigned long long)g_cur_fs_hash);
        }
        gp_draws[gp_n - 1]++;
    }
}

static void debug_draw(Prog *pr, CmdRec *r, bool indexed) {
    LOG("[draw] %s inst %llu mode %llu count %llu prog vs=%llx fs=%llx | vs cb %#x fs cb %#x | rt %d", indexed ? "e" : "a",
        (unsigned long long)(indexed ? r->x[6] : r->x[4]), (unsigned long long)r->x[0], (unsigned long long)r->x[2],
        (unsigned long long)st.program->stages[0].code_addr, (unsigned long long)st.program->stages[1].code_addr,
        pr->vi->cbuf_mask, pr->fi->cbuf_mask, st.rt.ncolor);
    for (int i = 0; i < st.rt.ncolor; i++) if (st.rt.color[i]) LOG(" %ux%u/f%#x", st.rt.color[i]->width, st.rt.color[i]->height, st.rt.color[i]->format);
    if (st.rt.depth) LOG(" d%#x %p", st.rt.depth->format, (void *)st.rt.depth);
    LOG(" | vp %.0f %.0f %.0f %.0f | attrs %#x blend %#x ds %02x%02x%02x poly %02x%02x chmask %08x\n", st.viewport[0][0], st.viewport[0][1],
        st.viewport[0][2], st.viewport[0][3], pr->vi->attr_mask, st.color_state[0], st.ds[0], st.ds[1], st.ds[2], st.poly[0], st.poly[1],
        st.channel_mask);
    for (int i = 0; i < st.rt.ncolor && i < 8; i++)
        if ((st.color_state[0] >> i) & 1)
            LOG("[draw]   blend%d %02x %02x %02x %02x %02x %02x %02x %02x\n", i, st.blend[i][0], st.blend[i][1], st.blend[i][2],
                st.blend[i][3], st.blend[i][4], st.blend[i][5], st.blend[i][6], st.blend[i][7]);
    if (getenv("LARECOMP_DEBUG_DATA")) {  // vertex streams 0-1 and fragment cbufs: the first floats
        for (int s = 0; s < 2; s++) {
            if (!st.vbuf[s].addr) continue;
            const float *v = (const float *)swr_las_pointer(st.vbuf[s].addr);
            LOG("[draw]   vbuf%d %llx size %llu:", s, (unsigned long long)st.vbuf[s].addr, (unsigned long long)st.vbuf[s].size);
            for (int k = 0; k < 16; k++) LOG(" %.4g", v[k]);
            LOG("\n");
        }
        // shader bank c (c >= 3) is API slot c - 3 (cbuf_base, see the ubo span code); vertex: pane colours / opacity of the UI
        for (int c = 3; c < 21; c++) {
            if (!((pr->vi->cbuf_mask >> c) & 1) || !st.ubuf[0][c - 3].addr) continue;
            const float *u = (const float *)swr_las_pointer(st.ubuf[0][c - 3].addr);
            LOG("[draw]   vcb%d %llx size %u:", c, (unsigned long long)st.ubuf[0][c - 3].addr, (unsigned)st.ubuf[0][c - 3].size);
            for (int k = 0; k < 48 && k * 4 < (int)st.ubuf[0][c - 3].size; k++) LOG(" %.6g", u[k]);
            LOG("\n");
        }
        for (int c = 3; c < 21; c++) {
            if (!((pr->fi->cbuf_mask >> c) & 1) || !st.ubuf[1][c - 3].addr) continue;
            const float *u = (const float *)swr_las_pointer(st.ubuf[1][c - 3].addr);
            LOG("[draw]   fcb%d %llx size %u:", c, (unsigned long long)st.ubuf[1][c - 3].addr, (unsigned)st.ubuf[1][c - 3].size);
            for (int k = 0; k < 96 && k * 4 < (int)st.ubuf[1][c - 3].size; k++) LOG(" %.6g", u[k]);
            LOG("\n");
        }
    }
    for (int i = 0; i < pr->fi->ntex && i < 64; i++) {  // fragment textures: guest size / format, allocation, scale
        NvnTexture *t = shader_texture_object(1, &pr->fi->tex[i]);
        const TexBackend *b = t ? (const TexBackend *)t->backend : NULL;
        if (!t) { LOG("[draw]   tex%d: none\n", i); continue; }
        if (getenv("LARECOMP_DEBUG_DATA") && t->format == 0x44 && t->width == 240 && t->height == 240 && t->addr) {
            // the guest's level 0 as linear BC3 blocks (build/tex_<ptr>_<w>x<h>.bc3; once per texture)
            static const void *seen[64]; static int nseen;
            bool dup = false;
            for (int s = 0; s < nseen; s++) dup |= seen[s] == t;
            if (!dup && nseen < 64) {
                seen[nseen++] = t;
                LevelLayout lv = tegra_level(&t->layout, 0);
                uint8_t *lin = malloc((size_t)lv.wb * lv.hb * 16);
                if (lin) {
                    tegra_deswizzle((const uint8_t *)swr_las_pointer(t->addr) + lv.offset, lin, lv.wb, lv.hb, 1, 16,
                                    lv.block_height_log2, lv.block_depth_log2);
                    char path[96];
                    snprintf(path, sizeof path, "build/tex_%p_%ux%u.bc3", (void *)t, t->width, t->height);
                    FILE *f = fopen(path, "wb");
                    if (f) { fwrite(lin, 16, (size_t)lv.wb * lv.hb, f); fclose(f); }
                    free(lin);
                }
            }
        }
        LOG("[draw]   tex%d: %p %ux%u f%#x sw %u%u%u%u lv %u -> %ux%u scale %.4f %.4f%s '%.63s'\n", i, (void *)t, t->width, t->height, t->format,
            t->swizzle[0], t->swizzle[1], t->swizzle[2], t->swizzle[3],
            b ? b->levels : 0, b ? b->width : 0, b ? b->height : 0, b ? b->sx : 0, b ? b->sy : 0, b && b->scalable ? " scalable" : "", t->label);
    }
}

// ================================================================== texture copies
typedef struct { uint64_t tex; NvnTextureView view; uint8_t has_view; int32_t region[6]; } TexRefRec;

static void copy_region_dims(NvnTexture *t, const TexRefRec *ref, const FormatInfo **fi, int32_t rg[6], int *level,
                             uint64_t *row, uint64_t *img) {
    *fi = nvn_format_info(t->format);
    memcpy(rg, ref->region, sizeof ref->region);
    if (!rg[3]) rg[3] = (int32_t)t->width;
    if (!rg[4]) rg[4] = (int32_t)t->height;
    if (!rg[5]) rg[5] = 1;
    *level = ref->has_view && (ref->view.setmask & 1) ? ref->view.base_level : 0;
    uint32_t wb = ((uint32_t)rg[3] + (*fi)->bw - 1) / (*fi)->bw, hb = ((uint32_t)rg[4] + (*fi)->bh - 1) / (*fi)->bh;
    *row = st.copy_row_stride ? st.copy_row_stride : (uint64_t)wb * (*fi)->bpb;
    *img = st.copy_image_stride ? st.copy_image_stride : *row * hb;
}

void vk_movie_luma(const uint8_t*,uint32_t,uint32_t,uint32_t);
static void copy_buffer_to_texture(uint64_t src, const TexRefRec *dst) {
    snap_reason = "buf2tex"; snapshots_invalidate(NULL);
    NvnTexture *t = (NvnTexture *)(uintptr_t)dst->tex;
    if (!t || !src) return;
    extern uint64_t g_tex_up_cum_ns, g_tex_up_cum_bytes;
    uint64_t up_t0 = SDL_GetTicksNS();
    void copy_buffer_to_texture_in(uint64_t src, const TexRefRec *dst, NvnTexture *t);
    copy_buffer_to_texture_in(src, dst, t);
    g_tex_up_cum_ns += SDL_GetTicksNS() - up_t0;
    (void)g_tex_up_cum_bytes;
}
void copy_buffer_to_texture_in(uint64_t src, const TexRefRec *dst, NvnTexture *t) {
    alias_before_write(t, 0, "upload");
    vk_end_pass();
    const FormatInfo *fi;
    int32_t rg[6];
    int level;
    uint64_t row, img;
    copy_region_dims(t, dst, &fi, rg, &level, &row, &img);
    if (!fi || !fi->bpb) return;
    TexBackend *b = vk_tex(t, false);  // prior CPU contents uploaded first
    renderer_mark_gpu_owned(t);
    if (b->aspect == (VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT)) return;
    if (b->astc_bw) {  // (blocks would need the CPU decode: not seen in the game yet)
        static int nlog;
        if (nlog++ < 5) LOG("[vk] buffer -> ASTC texture copy skipped (%ux%u)\n", t->width, t->height);
        return;
    }
    bool array = b->layers > 1 && b->depth == 1;
    uint32_t hb = ((uint32_t)rg[4] + fi->bh - 1) / fi->bh, wb = ((uint32_t)rg[3] + fi->bw - 1) / fi->bw;
    uint32_t out_bpb = fi->bpb == 3 ? 4 : fi->bpb;
    uint32_t nz = (uint32_t)rg[5];
    VkCommandBuffer cb = vk_cmd();
    vk_full_barrier(cb);
    uint64_t out_row = (uint64_t)wb * out_bpb;
    VkSpan s = vk_transient(out_row * hb * nz, 16);
    { extern uint64_t g_tex_up_cum_bytes; g_tex_up_cum_bytes += out_row * hb * nz; }
    {   // a movie picture can be being written as this copies it: wait, and copy again if it was (runtime/host1x.c)
        extern uint32_t swr_vic_copy_begin(const void *p, uint64_t n);
        extern int swr_vic_copy_torn(const void *p, uint64_t n, uint32_t s);
        const void *whole = swr_las_pointer(src);
        uint64_t whole_n = (uint64_t)row * hb * nz;
        for (int attempt = 0; attempt < 4; attempt++) {
            uint32_t seq = swr_vic_copy_begin(whole, whole_n);
            for (uint32_t z = 0; z < nz; z++)
                for (uint32_t y = 0; y < hb; y++) {
                    const uint8_t *sr = (const uint8_t *)swr_las_pointer(src + (uint64_t)z * img + (uint64_t)y * row);
                    uint8_t *dr = (uint8_t *)s.ptr + ((uint64_t)z * hb + y) * out_row;
                    if (out_bpb == fi->bpb) memcpy(dr, sr, out_row);
                    else for (uint32_t x = 0; x < wb; x++) { memcpy(dr + x * 4, sr + x * 3, 3); dr[x * 4 + 3] = 255; }
                }
            if (!swr_vic_copy_torn(whole, whole_n, seq)) break;
        }
    }
    if(t->format==1 && t->width==1920 && (t->height==1080 || t->height==1088) && level==0 && nz==1)
        vk_movie_luma(s.ptr,(uint32_t)out_row,(uint32_t)rg[3],(uint32_t)rg[4]);
    if (level == 0 && nz == 1 && fi->bpb == 16 && fi->bw == 4 && fi->bh == 4 && rg[0] == 0 && rg[1] == 0) {  // button prompts (runtime/las/host.c); vk_tex re-sends them when the controller changes
        extern int texpatch_identify_blocks(const uint8_t *lin, uint32_t w, uint32_t h);
        extern uint32_t texpatch_generation(void);
        extern void texpatch_apply(int id, uint32_t lv, uint8_t *blocks, uint32_t w, uint32_t h, uint32_t row);
        int id = texpatch_identify_blocks((const uint8_t *)s.ptr, (uint32_t)rg[3], (uint32_t)rg[4]);
        if (id >= 0) { b->tp = id + 1; b->tp_gen = texpatch_generation(); texpatch_apply(id, 0, (uint8_t *)s.ptr, (uint32_t)rg[3], (uint32_t)rg[4], (uint32_t)out_row); }
        else if (b->tp > 0) b->tp = -1;  // the memory was reused for another image
    }
    VkBufferImageCopy c = {.bufferOffset = s.off, .bufferRowLength = wb * fi->bw, .bufferImageHeight = hb * fi->bh,
                           .imageSubresource = {b->aspect & VK_IMAGE_ASPECT_DEPTH_BIT ? VK_IMAGE_ASPECT_DEPTH_BIT : b->aspect,
                                                (uint32_t)level, array ? (uint32_t)rg[2] : 0, array ? nz : 1},
                           .imageOffset = {rg[0], rg[1], array ? 0 : rg[2]},
                           .imageExtent = {(uint32_t)rg[3], (uint32_t)rg[4], array ? 1 : nz}};
    rec_CmdCopyBufferToImage(cb, s.buf, b->image, VK_IMAGE_LAYOUT_GENERAL, 1, &c);
}

static void copy_texture_to_buffer(const TexRefRec *src, uint64_t dst) {
    NvnTexture *t = (NvnTexture *)(uintptr_t)src->tex;
    if (!t || !dst || dst < HEAP_BASE) return;
    t = alias_read(t);
    vk_end_pass();
    const FormatInfo *fi;
    int32_t rg[6];
    int level;
    uint64_t row, img;
    copy_region_dims(t, src, &fi, rg, &level, &row, &img);
    if (!fi || !fi->bpb || fi->bpb == 3 || row % fi->bpb) return;
    extern void vk_tex_upscale_off(NvnTexture *t);  // (texture upscaling: copies read the game's own image)
    vk_tex_upscale_off(t);
    TexBackend *b = vk_tex(t, false);
    float tsx, tsy;
    renderer_texture_scale(t, &tsx, &tsy);
    VkCommandBuffer cb = vk_cmd();
    vk_full_barrier(cb);
    VkImage srcimg = b->image;
    VmaAllocation small_mem = NULL;
    if ((tsx != 1 || tsy != 1) && level == 0 && !renderer_format_is_depth(t->format)) {
        // the CPU expects guest-sized texels: filter the scaled allocation down first
        VkImageCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D, .format = b->format,
                                .extent = {t->width, t->height, 1}, .mipLevels = 1, .arrayLayers = 1, .samples = VK_SAMPLE_COUNT_1_BIT,
                                .tiling = VK_IMAGE_TILING_OPTIMAL, .usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT};
        VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE};
        VK_CHECK(vmaCreateImage(g_vk.vma, &ci, &ai, &srcimg, &small_mem, NULL));
        vk_image_init_layout(cb, srcimg, VK_IMAGE_ASPECT_COLOR_BIT);
        VkImageBlit bl = {.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .srcOffsets = {{0, 0, 0}, {(int32_t)lroundf(t->width * tsx), (int32_t)lroundf(t->height * tsy), 1}},  // (the contents)
                          .dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .dstOffsets = {{0, 0, 0}, {(int32_t)t->width, (int32_t)t->height, 1}}};
        rec_CmdBlitImage(cb, b->image, VK_IMAGE_LAYOUT_GENERAL, srcimg, VK_IMAGE_LAYOUT_GENERAL, 1, &bl, VK_FILTER_LINEAR);
        vk_full_barrier(cb);
    }
    bool array = b->layers > 1 && b->depth == 1;
    uint32_t nz = (uint32_t)rg[5];
    uint64_t total = img * nz;
    VkSpan out = vk_readback(total);
    VkBufferImageCopy c = {.bufferOffset = out.off, .bufferRowLength = (uint32_t)(row / fi->bpb) * fi->bw,
                           .bufferImageHeight = (uint32_t)(img / row) * fi->bh,
                           .imageSubresource = {b->aspect & VK_IMAGE_ASPECT_DEPTH_BIT ? VK_IMAGE_ASPECT_DEPTH_BIT : b->aspect,
                                                (uint32_t)level, array ? (uint32_t)rg[2] : 0, array ? nz : 1},
                           .imageOffset = {rg[0], rg[1], array ? 0 : rg[2]},
                           .imageExtent = {(uint32_t)rg[3], (uint32_t)rg[4], array ? 1 : nz}};
    rec_CmdCopyImageToBuffer(cb, srcimg, VK_IMAGE_LAYOUT_GENERAL, out.buf, 1, &c);
    wait_why = "texture -> buffer readback";
    renderer_flush();  // the CPU may read the result right after the fence
    memcpy(swr_las_pointer(dst), out.ptr, total);
    if (small_mem) vmaDestroyImage(g_vk.vma, srcimg, small_mem);
}

// Scaled depth copies (the game's depth pyramid) are blits, but a depth format needn't support being a blit destination:
// Intel's drivers don't for D32_SFLOAT_S8_UINT (validation on a UHD 770; a suspect in the UHD 630's crash after a
// depth pass, issues #8, #46). There the depth goes the long way round with transfers only: to a buffer, into an
// unsigned-integer colour image with the same bits per texel, blitted (nearest: bits kept) into a second one at the
// new size, back to the buffer, and into the depth image. The regions are copy_texture's, already cut to the
// contents' extent (Dynamic resolution's sub-rect, issue #191's content_extent) and kept inside their levels.
// The scratch buffer and images are sized by the source and destination *levels* (not the regions, which follow the
// render scale), so a changing scale doesn't regrow them; outgrown ones are destroyed once the submissions that may
// use them are done. All of it (and depth_blit_ok's table) belongs to the translating thread: the render thread, or
// the game's GPU thread with LARECOMP_RENDER_THREAD=0 - copy_texture runs nowhere else.
static bool depth_blit_ok(VkFormat f) {
    static VkFormat known[8];
    static bool ok[8];
    static int n;
    for (int i = 0; i < n; i++) if (known[i] == f) return ok[i];
    VkFormatProperties fp;
    vkGetPhysicalDeviceFormatProperties(g_vk.phys, f, &fp);
    bool r = (fp.optimalTilingFeatures & VK_FORMAT_FEATURE_BLIT_SRC_BIT) && (fp.optimalTilingFeatures & VK_FORMAT_FEATURE_BLIT_DST_BIT);
    if (n < 8) { known[n] = f; ok[n++] = r; }
    if (!r) LOG("[vk] depth format %d can't be blitted here: scaled depth copies go through a colour image\n", f);
    return r;
}

typedef struct { VkImage img; VmaAllocation mem; uint32_t w, h; } ScratchImage;

static bool scratch_image(ScratchImage *si, uint32_t w, uint32_t h, VkFormat fmt) {
    if (si->img && si->w >= w && si->h >= h) return true;
    if (si->w > w) w = si->w;
    if (si->h > h) h = si->h;
    VkImageCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D, .format = fmt,
                            .extent = {w, h, 1}, .mipLevels = 1, .arrayLayers = 1, .samples = VK_SAMPLE_COUNT_1_BIT,
                            .tiling = VK_IMAGE_TILING_OPTIMAL,
                            .usage = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT};
    VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE};
    VkImage img;
    VmaAllocation mem;
    if (vmaCreateImage(g_vk.vma, &ci, &ai, &img, &mem, NULL) != VK_SUCCESS) return false;
    if (si->img) vk_defer_image(si->img, si->mem);  // (no views: never sampled or rendered to)
    vk_image_init_layout(vk_upload_cmd(), img, VK_IMAGE_ASPECT_COLOR_BIT);
    *si = (ScratchImage){img, mem, w, h};
    return true;
}

static void depth_blit_via_color(VkCommandBuffer cb, TexBackend *s, TexBackend *d, uint32_t slv, uint32_t sly, int sx, int sy,
                                 int sw, int sh, uint32_t dlv, uint32_t dly, int dx, int dy, int dw, int dh) {
    if (s->samples != 1 || d->samples != 1) return;  // (buffer copies and blits are single-sample only, as before)
    // bits per texel of the depth aspect in a buffer: 4 (D32 / X8_D24 variants) or 2 (D16)
    uint32_t bpp = s->format == VK_FORMAT_D16_UNORM || s->format == VK_FORMAT_D16_UNORM_S8_UINT ? 2 : 4;
    VkFormat cf = bpp == 2 ? VK_FORMAT_R16_UINT : VK_FORMAT_R32_UINT;
    static VkBuffer buf;
    static VmaAllocation buf_mem;
    static VkDeviceSize buf_size;
    static struct { VkBuffer buf; VmaAllocation mem; uint64_t seq; } old[8];  // outgrown buffers, until their work is done
    static ScratchImage a[2], b[2];  // per colour format (R16 / R32)
    uint64_t done = vk_completed_seq();
    for (int i = 0; i < 8; i++)
        if (old[i].buf && old[i].seq <= done) { vmaDestroyBuffer(g_vk.vma, old[i].buf, old[i].mem); old[i].buf = VK_NULL_HANDLE; }
    uint32_t slw = level_extent(s->width, slv), slh = level_extent(s->height, slv);
    uint32_t dlw = level_extent(d->width, dlv), dlh = level_extent(d->height, dlv);
    VkDeviceSize need = (VkDeviceSize)(slw * slh > dlw * dlh ? slw * slh : dlw * dlh) * bpp;
    if (need > buf_size) {
        if (need < buf_size * 2) need = buf_size * 2;
        VkBufferCreateInfo bi = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = need,
                                 .usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT};
        VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE};
        VkBuffer nb;
        VmaAllocation nm;
        if (vmaCreateBuffer(g_vk.vma, &bi, &ai, &nb, &nm, NULL) != VK_SUCCESS) return;
        if (buf) {
            int i = 0;
            while (i < 8 && old[i].buf) i++;
            if (i < 8) old[i].buf = buf, old[i].mem = buf_mem, old[i].seq = vk_pending_seq();
            // (else kept, never freed: 8 outgrown in flight at once, with each at least twice the last - not seen)
        }
        buf = nb; buf_mem = nm; buf_size = need;
    }
    int k = bpp == 2 ? 0 : 1;
    if (!scratch_image(&a[k], slw, slh, cf) || !scratch_image(&b[k], dlw, dlh, cf)) return;
    VkBufferImageCopy c = {.imageSubresource = {VK_IMAGE_ASPECT_DEPTH_BIT, slv, sly, 1}, .imageOffset = {sx, sy, 0},
                           .imageExtent = {(uint32_t)sw, (uint32_t)sh, 1}};
    rec_CmdCopyImageToBuffer(cb, s->image, VK_IMAGE_LAYOUT_GENERAL, buf, 1, &c);
    vk_full_barrier(cb);
    c.imageSubresource = (VkImageSubresourceLayers){VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    c.imageOffset = (VkOffset3D){0, 0, 0};
    rec_CmdCopyBufferToImage(cb, buf, a[k].img, VK_IMAGE_LAYOUT_GENERAL, 1, &c);
    vk_full_barrier(cb);
    VkImageBlit bl = {.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .srcOffsets = {{0, 0, 0}, {sw, sh, 1}},
                      .dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .dstOffsets = {{0, 0, 0}, {dw, dh, 1}}};
    rec_CmdBlitImage(cb, a[k].img, VK_IMAGE_LAYOUT_GENERAL, b[k].img, VK_IMAGE_LAYOUT_GENERAL, 1, &bl, VK_FILTER_NEAREST);
    vk_full_barrier(cb);
    c.imageExtent = (VkExtent3D){(uint32_t)dw, (uint32_t)dh, 1};
    rec_CmdCopyImageToBuffer(cb, b[k].img, VK_IMAGE_LAYOUT_GENERAL, buf, 1, &c);
    vk_full_barrier(cb);
    c.imageSubresource = (VkImageSubresourceLayers){VK_IMAGE_ASPECT_DEPTH_BIT, dlv, dly, 1};
    c.imageOffset = (VkOffset3D){dx, dy, 0};
    rec_CmdCopyBufferToImage(cb, buf, d->image, VK_IMAGE_LAYOUT_GENERAL, 1, &c);
}

static bool depth_upsample_draw(VkCommandBuffer cb, TexBackend *s, TexBackend *d, uint32_t slv, uint32_t sly, int sx, int sy,
                                int sw, int sh, uint32_t dlv, uint32_t dly, int dx, int dy, int dw, int dh);
static void copy_texture(const TexRefRec *src, const TexRefRec *dst, uint64_t flags) {
    snap_reason = "tex2tex"; snapshots_invalidate(NULL);
    NvnTexture *st_ = (NvnTexture *)(uintptr_t)src->tex, *dt = (NvnTexture *)(uintptr_t)dst->tex;
    if (!st_ || !dt) return;
    vk_end_pass();
    if (dl_on == 2) renderer_flush();  // (LARECOMP_VK_DEVLOST_TRACE=2: each copy its own submission, waited on)
    gp_mark(vk_cmd(), "copy texture %ux%u -> %ux%u", st_->width, st_->height, dt->width, dt->height);
    dl_note("copy texture %ux%u f%#x -> %ux%u f%#x (%p -> %p)", st_->width, st_->height, st_->format, dt->width, dt->height,
            dt->format, (void *)st_, (void *)dt);
    extern void vk_tex_upscale_off(NvnTexture *t);  // (texture upscaling: copies read the game's own image)
    vk_tex_upscale_off(st_);
    TexBackend *s = vk_tex(st_, false), *d = vk_tex(dt, true);
    renderer_mark_gpu_owned(dt);
    if (renderer_texture_presented(dt) && st_->width == dt->width && st_->height == dt->height) renderer_texture_mark_presented(st_);
    renderer_texture_first_write(dt);
    renderer_texture_level_fresh(dt);
    const int32_t *sr = src->region, *dr = dst->region;
    float ssx, ssy, dsx, dsy;
    renderer_texture_scale(st_, &ssx, &ssy);
    renderer_texture_scale(dt, &dsx, &dsy);
    int sx0 = (int)lroundf(sr[0] * ssx), sy0 = (int)lroundf(sr[1] * ssy);
    int dx0 = (int)lroundf(dr[0] * dsx), dy0 = (int)lroundf(dr[1] * dsy);
    int sw = sr[3] ? (int)lroundf(sr[3] * ssx) : (int)lroundf(st_->width * ssx), sh = sr[4] ? (int)lroundf(sr[4] * ssy) : (int)lroundf(st_->height * ssy);
    int dw = dr[3] ? (int)lroundf(dr[3] * dsx) : (int)lroundf(dt->width * dsx), dh = dr[4] ? (int)lroundf(dr[4] * dsy) : (int)lroundf(dt->height * dsy);
    uint32_t slv = src->has_view && (src->view.setmask & 1) ? src->view.base_level : 0;
    uint32_t dlv = dst->has_view && (dst->view.setmask & 1) ? dst->view.base_level : 0;
    uint32_t sly = src->has_view && (src->view.setmask & 2) ? src->view.min_layer : 0;
    uint32_t dly = dst->has_view && (dst->view.setmask & 2) ? dst->view.min_layer : 0;
    if (slv >= s->levels || dlv >= d->levels || sly >= s->layers || dly >= d->layers) return;
    {   // whole-image regions are the contents' extent in the level, and every region stays inside its level: scaled
        // allocations (internal resolution below 1x) round guest regions past the edge, and out-of-bounds copies /
        // blits are undefined in Vulkan (garbage that changed every frame on NVIDIA: flicker in the depth pyramid's
        // users). Dynamic resolution draws into the top-left part of the allocation: the rest holds older frames, and
        // a whole-image copy of it into a texture of another scale (the save slot's screenshot, 192x108) took those
        // along (the frame small in a corner, stale frames around it)
        int slw = (int)level_extent(s->width, slv), slh = (int)level_extent(s->height, slv);
        int dlw = (int)level_extent(d->width, dlv), dlh = (int)level_extent(d->height, dlv);
        int scw = content_extent(slw, s->scalable, s->sx, s->ax), sch = content_extent(slh, s->scalable, s->sy, s->ay);
        int dcw = content_extent(dlw, d->scalable, d->sx, d->ax), dch = content_extent(dlh, d->scalable, d->sy, d->ay);
        bool same_part = slw == dlw && slh == dlh && scw == dcw && sch == dch;  // (contents in the same part of equal images)
        if (!sr[3]) sw = scw - sx0;
        if (!sr[4]) sh = sch - sy0;
        if (!dr[3]) dw = dcw - dx0;
        if (!dr[4]) dh = dch - dy0;
        if (same_part && sx0 == 0 && sy0 == 0 && dx0 == 0 && dy0 == 0 && sw == scw && sh == sch && dw == dcw && dh == dch)
            sw = dw = slw, sh = dh = slh;  // (the same part of images of one size: the whole image, which may alias)
        if (sx0 + sw > slw) sw = slw - sx0;
        if (sy0 + sh > slh) sh = slh - sy0;
        if (dx0 + dw > dlw) dw = dlw - dx0;
        if (dy0 + dh > dlh) dh = dlh - dy0;
        if (sw <= 0 || sh <= 0 || dw <= 0 || dh <= 0) return;
    }
    if (g_debug_frame || ct_on())
        LOG("[copytex] %p %ux%u f%#x lv%u (%d,%d %dx%d) [%ux%u] -> %p %ux%u f%#x lv%u (%d,%d %dx%d) [%ux%u] phys (%d,%d %dx%d) -> (%d,%d %dx%d) flags %llx\n",
            (void *)st_, st_->width, st_->height, st_->format, slv, sr[0], sr[1], sr[3], sr[4], s->width, s->height, (void *)dt, dt->width,
            dt->height, dt->format, dlv, dr[0], dr[1], dr[3], dr[4], d->width, d->height, sx0, sy0, sw, sh, dx0, dy0, dw, dh,
            (unsigned long long)flags);
    if (copy_opt() && sx0 == 0 && sy0 == 0 && dx0 == 0 && dy0 == 0 && sw == (int)s->width && sh == (int)s->height && dw == (int)d->width &&
        dh == (int)d->height && slv == 0 && dlv == 0 && sly == 0 && dly == 0 && alias_make(st_, dt, s, d)) {
        if (ct_on()) LOG("[ct] alias made %p -> %p\n", (void *)st_, (void *)dt);
        return;
    }
    alias_before_write(dt, 0, "copy dst");
    if (naliases) s = alias_read(st_)->backend;
    VkCommandBuffer cb = vk_cmd();
    vk_full_barrier(cb);
    VkImageAspectFlags sa = s->aspect, da = d->aspect;
    if (s->samples > 1 && d->samples == 1 && sw == dw && sh == dh && s->format == d->format && !(sa & VK_IMAGE_ASPECT_DEPTH_BIT)) {
        VkImageResolve rv = {.srcSubresource = {sa, slv, sly, 1}, .srcOffset = {sx0, sy0, 0}, .dstSubresource = {da, dlv, dly, 1},
                             .dstOffset = {dx0, dy0, 0}, .extent = {(uint32_t)sw, (uint32_t)sh, 1}};
        rec_CmdResolveImage(cb, s->image, VK_IMAGE_LAYOUT_GENERAL, d->image, VK_IMAGE_LAYOUT_GENERAL, 1, &rv);
        return;
    }
    if (s->samples != d->samples) return;
    if (sw == dw && sh == dh && s->format == d->format) {
        VkImageCopy c = {.srcSubresource = {sa, slv, sly, 1}, .srcOffset = {sx0, sy0, 0}, .dstSubresource = {da, dlv, dly, 1},
                         .dstOffset = {dx0, dy0, 0}, .extent = {(uint32_t)sw, (uint32_t)sh, 1}};
        rec_CmdCopyImage(cb, s->image, VK_IMAGE_LAYOUT_GENERAL, d->image, VK_IMAGE_LAYOUT_GENERAL, 1, &c);
        return;
    }
    // scaled / converting copy: the game builds its depth pyramid this way (nearest), colour copies filter if asked
    bool depth = (sa | da) & (VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT);
    if (depth && s->format != d->format) return;
    static int via_color = -1;  // LARECOMP_VK_DEPTH_BLIT_VIA_COLOR=1: always (tests on GPUs that can blit depth)
    if (via_color < 0) via_color = getenv("LARECOMP_VK_DEPTH_BLIT_VIA_COLOR") ? atoi(getenv("LARECOMP_VK_DEPTH_BLIT_VIA_COLOR")) : 0;
    // a depth copy that upsamples, or rescales by an uneven ratio between images of different scales (the AO depth at the
    // Deck's 0.667x: 640x400 -> 480x270, issue #413), interpolates (as metal.m / renderer.m do: issue #356); nearest
    // skipped rows unevenly there. LARECOMP_DEPTH_UP_NEAREST=1: as before
    static int up_nearest = -1;
    if (up_nearest < 0) up_nearest = getenv("LARECOMP_DEPTH_UP_NEAREST") != NULL;
    bool uneven = dw > sw || dh > sh || ((ssx != dsx || ssy != dsy) && (sw % dw || sh % dh));
    if (depth && !up_nearest && (sa & da & VK_IMAGE_ASPECT_DEPTH_BIT) && uneven &&
        depth_upsample_draw(cb, s, d, slv, sly, sx0, sy0, sw, sh, dlv, dly, dx0, dy0, dw, dh))
        return;
    if (depth && (sa & da & VK_IMAGE_ASPECT_DEPTH_BIT) && (via_color || !depth_blit_ok(d->format) || !depth_blit_ok(s->format))) {
        dl_note("  depth blit via colour %p lv%u (%d,%d %dx%d) -> %p lv%u (%d,%d %dx%d)", (void *)s->image, slv, sx0, sy0, sw, sh,
                (void *)d->image, dlv, dx0, dy0, dw, dh);
        depth_blit_via_color(cb, s, d, slv, sly, sx0, sy0, sw, sh, dlv, dly, dx0, dy0, dw, dh);
        return;
    }
    VkImageBlit bl = {.srcSubresource = {depth ? (sa & VK_IMAGE_ASPECT_DEPTH_BIT ? VK_IMAGE_ASPECT_DEPTH_BIT : sa) : sa, slv, sly, 1},
                      .srcOffsets = {{sx0, sy0, 0}, {sx0 + sw, sy0 + sh, 1}},
                      .dstSubresource = {depth ? (da & VK_IMAGE_ASPECT_DEPTH_BIT ? VK_IMAGE_ASPECT_DEPTH_BIT : da) : da, dlv, dly, 1},
                      .dstOffsets = {{dx0, dy0, 0}, {dx0 + dw, dy0 + dh, 1}}};
    bool linear = (flags & 1) && !depth && !rt_kind(st_->format);
    dl_note("  blit %p lv%u/%u %ux%u (%d,%d %dx%d) -> %p lv%u/%u %ux%u (%d,%d %dx%d) %s", (void *)s->image, slv, s->levels, s->width,
            s->height, sx0, sy0, sw, sh, (void *)d->image, dlv, d->levels, d->width, d->height, dx0, dy0, dw, dh, linear ? "linear" : "nearest");
    rec_CmdBlitImage(cb, s->image, VK_IMAGE_LAYOUT_GENERAL, d->image, VK_IMAGE_LAYOUT_GENERAL, 1, &bl, linear ? VK_FILTER_LINEAR : VK_FILTER_NEAREST);
}

// ================================================================== present helpers (device.c)
static VkPipelineLayout present_layout;
static VkDescriptorSetLayout present_set_layout;

// ---- decoded video into its texture (textures.c renderer_upload_nv12 / upload_pending, render thread): the NV12
// planes go into two images (R8, R8G8: reused while the size stays), and a fullscreen draw converts them into the
// texture through a UNORM view (the bytes as the RGBA upload wrote them: no sRGB encoding). Recorded into the upload
// command buffer, ahead of the frame that samples the texture.
static bool nv12_plane(TexBackend *p, VkFormat f, uint32_t w, uint32_t h, VkCommandBuffer cb) {
    if (p->image) vk_views_forget(p);  // (a new size: the old image is left to the driver's teardown - one per movie size)
    VkImageCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D, .format = f,
                            .extent = {w, h, 1}, .mipLevels = 1, .arrayLayers = 1, .samples = VK_SAMPLE_COUNT_1_BIT,
                            .tiling = VK_IMAGE_TILING_OPTIMAL, .usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT};
    VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE};
    *p = (TexBackend){0};
    if (vmaCreateImage(g_vk.vma, &ci, &ai, &p->image, &p->mem, NULL) != VK_SUCCESS) { p->image = VK_NULL_HANDLE; return false; }
    vk_image_init_layout(cb, p->image, VK_IMAGE_ASPECT_COLOR_BIT);
    p->format = f; p->width = w; p->height = h; p->depth = 1; p->levels = p->layers = p->samples = 1;
    p->aspect = VK_IMAGE_ASPECT_COLOR_BIT; p->base_type = VK_IMAGE_VIEW_TYPE_2D; p->gpu_owned = true;
    return true;
}

void vk_convert_nv12(TexBackend *b, const void *nv12, uint32_t w, uint32_t h, uint32_t stride, uint32_t uv_off) {
    static TexBackend py, puv;
    static VkDescriptorSetLayout dsl;
    static VkPipelineLayout layout;
    static VkPipeline pipes[2];  // RGBA8, BGRA8 targets
    VkCommandBuffer cb = vk_upload_cmd();
    bool bgra = b->format == VK_FORMAT_B8G8R8A8_UNORM || b->format == VK_FORMAT_B8G8R8A8_SRGB;
    VkFormat raw = bgra ? VK_FORMAT_B8G8R8A8_UNORM : VK_FORMAT_R8G8B8A8_UNORM;
    if (!layout) {
        VkDescriptorSetLayoutBinding bd[2] = {{0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, NULL},
                                              {1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, NULL}};
        VkDescriptorSetLayoutCreateInfo li = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, .bindingCount = 2, .pBindings = bd};
        VK_CHECK(vkCreateDescriptorSetLayout(g_vk.dev, &li, NULL, &dsl));
        VkPipelineLayoutCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .setLayoutCount = 1, .pSetLayouts = &dsl};
        VK_CHECK(vkCreatePipelineLayout(g_vk.dev, &ci, NULL, &layout));
        LOG("[movie] video frames converted to RGBA on the GPU\n");
    }
    if (!pipes[bgra]) {
        VkPipelineShaderStageCreateInfo stages[2] = {
            {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_VERTEX_BIT,
             .module = vk_builtin_shader("nv12.vert"), .pName = "main"},
            {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_FRAGMENT_BIT,
             .module = vk_builtin_shader("nv12.frag"), .pName = "main"}};
        VkPipelineVertexInputStateCreateInfo vi = {.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
        VkPipelineInputAssemblyStateCreateInfo ia = {.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,
                                                     .topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST};
        VkPipelineViewportStateCreateInfo vs = {.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO, .viewportCount = 1,
                                                .scissorCount = 1};
        VkPipelineRasterizationStateCreateInfo rs = {.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO,
                                                     .polygonMode = VK_POLYGON_MODE_FILL, .lineWidth = 1};
        VkPipelineMultisampleStateCreateInfo ms = {.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO,
                                                   .rasterizationSamples = VK_SAMPLE_COUNT_1_BIT};
        VkPipelineColorBlendAttachmentState cba = {.colorWriteMask = 0xF};
        VkPipelineColorBlendStateCreateInfo cbs = {.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO, .attachmentCount = 1,
                                                   .pAttachments = &cba};
        VkDynamicState dyn[3] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
        uint32_t ndyn = 2;
        fullscreen_vertex_dyn(dyn, &ndyn, 3);
        VkPipelineDynamicStateCreateInfo dy = {.sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO, .dynamicStateCount = ndyn,
                                               .pDynamicStates = dyn};
        VkPipelineRenderingCreateInfo ri = {.sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO, .colorAttachmentCount = 1,
                                            .pColorAttachmentFormats = &raw};
        VkPipelineDepthStencilStateCreateInfo ds = {.sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
        VkGraphicsPipelineCreateInfo pi = {.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, .pNext = &ri, .stageCount = 2,
                                           .pStages = stages, .pVertexInputState = &vi, .pInputAssemblyState = &ia,
                                           .pViewportState = &vs, .pRasterizationState = &rs, .pMultisampleState = &ms,
                                           .pDepthStencilState = &ds, .pColorBlendState = &cbs, .pDynamicState = &dy, .layout = layout};
        if (vkCreateGraphicsPipelines(g_vk.dev, g_vk.pcache, 1, &pi, NULL, &pipes[bgra]) != VK_SUCCESS) {
            LOG("[movie] NV12 pipeline failed\n");
            pipes[bgra] = VK_NULL_HANDLE;
            return;
        }
    }
    if (py.width != w || py.height != h || !py.image)
        if (!nv12_plane(&py, VK_FORMAT_R8_UNORM, w, h, cb) || !nv12_plane(&puv, VK_FORMAT_R8G8_UNORM, w / 2, h / 2, cb)) return;
    VkComponentMapping ident = {0};  // (VK_COMPONENT_SWIZZLE_IDENTITY)
    VkImageView vy = vk_image_view(&py, VK_IMAGE_VIEW_TYPE_2D, VK_FORMAT_R8_UNORM, 0, 1, 0, 1, ident, VK_IMAGE_ASPECT_COLOR_BIT);
    VkImageView vuv = vk_image_view(&puv, VK_IMAGE_VIEW_TYPE_2D, VK_FORMAT_R8G8_UNORM, 0, 1, 0, 1, ident, VK_IMAGE_ASPECT_COLOR_BIT);
    VkImageView vt = vk_image_view(b, VK_IMAGE_VIEW_TYPE_2D, raw, 0, 1, 0, 1, ident, VK_IMAGE_ASPECT_COLOR_BIT);
    if (!vy || !vuv || !vt) return;
    VkSpan s = vk_transient_copy(nv12, (uint64_t)uv_off + (uint64_t)stride * (h / 2), 16);
    VkBufferImageCopy c[2] = {
        {.bufferOffset = s.off, .bufferRowLength = stride, .imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
         .imageExtent = {w, h, 1}},
        {.bufferOffset = s.off + uv_off, .bufferRowLength = stride / 2, .imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
         .imageExtent = {w / 2, h / 2, 1}}};
    vk_full_barrier(cb);
    rec_CmdCopyBufferToImage(cb, s.buf, py.image, VK_IMAGE_LAYOUT_GENERAL, 1, &c[0]);
    rec_CmdCopyBufferToImage(cb, s.buf, puv.image, VK_IMAGE_LAYOUT_GENERAL, 1, &c[1]);
    vk_full_barrier(cb);
    VkDescriptorSet set = vk_alloc_set(dsl);
    VkDescriptorImageInfo ii[2] = {{vk_default_sampler(true), vy, VK_IMAGE_LAYOUT_GENERAL},
                                   {vk_default_sampler(true), vuv, VK_IMAGE_LAYOUT_GENERAL}};
    VkWriteDescriptorSet wr[2] = {
        {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = set, .dstBinding = 0, .descriptorCount = 1,
         .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, .pImageInfo = &ii[0]},
        {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = set, .dstBinding = 1, .descriptorCount = 1,
         .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, .pImageInfo = &ii[1]}};
    rec_UpdateDescriptorSets(2, wr);
    uint32_t rw = w < b->width ? w : b->width, rh = h < b->height ? h : b->height;
    VkRenderingAttachmentInfo ca = {.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO, .imageView = vt,
                                    .imageLayout = VK_IMAGE_LAYOUT_GENERAL, .loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE,
                                    .storeOp = VK_ATTACHMENT_STORE_OP_STORE};
    VkRenderingInfo ri = {.sType = VK_STRUCTURE_TYPE_RENDERING_INFO, .renderArea = {{0, 0}, {rw, rh}}, .layerCount = 1,
                          .colorAttachmentCount = 1, .pColorAttachments = &ca};
    rec_CmdBeginRendering(cb, &ri);
    rec_CmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, pipes[bgra]);
    rec_CmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, layout, 0, 1, &set, 0, NULL);
    VkViewport vp = {0, 0, (float)rw, (float)rh, 0, 1};
    VkRect2D sc = {{0, 0}, {rw, rh}};
    rec_CmdSetViewport(cb, 0, 1, &vp);
    rec_CmdSetScissor(cb, 0, 1, &sc);
    fullscreen_vertex_bind(cb);
    rec_CmdDraw(cb, 3, 1, 0, 0);
    rec_CmdEndRendering(cb);
    vk_full_barrier(cb);
}

static VkPipeline present_pipeline(VkFormat fmt) {
    static struct { VkFormat f; VkPipeline p; } cache[4];
    for (int i = 0; i < 4; i++) if (cache[i].p && cache[i].f == fmt) return cache[i].p;
    if (!present_layout) {
        VkDescriptorSetLayoutBinding b = {0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, NULL};
        VkDescriptorSetLayoutCreateInfo li = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, .bindingCount = 1, .pBindings = &b};
        VK_CHECK(vkCreateDescriptorSetLayout(g_vk.dev, &li, NULL, &present_set_layout));
        // (vertex: flip + crop, 32 bytes; fragment: the screen filter, 16 more)
        VkPushConstantRange r = {VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, 48};
        VkPipelineLayoutCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .setLayoutCount = 1,
                                         .pSetLayouts = &present_set_layout, .pushConstantRangeCount = 1, .pPushConstantRanges = &r};
        VK_CHECK(vkCreatePipelineLayout(g_vk.dev, &ci, NULL, &present_layout));
    }
    VkPipelineShaderStageCreateInfo stages[2] = {
        {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_VERTEX_BIT,
         .module = vk_builtin_shader("present.vert"), .pName = "main"},
        {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_FRAGMENT_BIT,
         .module = vk_builtin_shader("present.frag"), .pName = "main"}};
    VkPipelineVertexInputStateCreateInfo vi = {.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
    VkPipelineInputAssemblyStateCreateInfo ia = {.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,
                                                 .topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST};
    VkPipelineViewportStateCreateInfo vs = {.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO, .viewportCount = 1, .scissorCount = 1};
    VkPipelineRasterizationStateCreateInfo rs = {.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO,
                                                 .polygonMode = VK_POLYGON_MODE_FILL, .lineWidth = 1};
    VkPipelineMultisampleStateCreateInfo ms = {.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO,
                                               .rasterizationSamples = VK_SAMPLE_COUNT_1_BIT};
    VkPipelineColorBlendAttachmentState cba = {.colorWriteMask = 0xF};
    VkPipelineColorBlendStateCreateInfo cb = {.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO, .attachmentCount = 1,
                                              .pAttachments = &cba};
    VkDynamicState dyn[3] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
    uint32_t ndyn = 2;
    fullscreen_vertex_dyn(dyn, &ndyn, 3);
    VkPipelineDynamicStateCreateInfo dy = {.sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO, .dynamicStateCount = ndyn, .pDynamicStates = dyn};
    VkPipelineRenderingCreateInfo ri = {.sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO, .colorAttachmentCount = 1,
                                        .pColorAttachmentFormats = &fmt};
    VkPipelineDepthStencilStateCreateInfo ds = {.sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
    VkGraphicsPipelineCreateInfo pi = {.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, .pNext = &ri, .stageCount = 2,
                                       .pStages = stages, .pVertexInputState = &vi, .pInputAssemblyState = &ia, .pViewportState = &vs,
                                       .pRasterizationState = &rs, .pMultisampleState = &ms, .pDepthStencilState = &ds,
                                       .pColorBlendState = &cb, .pDynamicState = &dy, .layout = present_layout};
    VkPipeline p;
    VK_CHECK(vkCreateGraphicsPipelines(g_vk.dev, g_vk.pcache, 1, &pi, NULL, &p));
    for (int i = 0; i < 4; i++) if (!cache[i].p) { cache[i].f = fmt; cache[i].p = p; break; }
    return p;
}

// Scanout shows the bytes the game wrote: sRGB images are read through a UNORM view (no decode), like metal.m.
static VkImageView raw_view(TexBackend *b) {
    VkFormat f = b->format == VK_FORMAT_R8G8B8A8_SRGB ? VK_FORMAT_R8G8B8A8_UNORM
               : b->format == VK_FORMAT_B8G8R8A8_SRGB ? VK_FORMAT_B8G8R8A8_UNORM : b->format;
    static const VkComponentMapping id = {0};
    return vk_image_view(b, VK_IMAGE_VIEW_TYPE_2D, f, 0, 1, 0, 1, id, VK_IMAGE_ASPECT_COLOR_BIT);
}

// ---- post passes (Video tab "Anti-aliasing" / "Upscaler"): SMAA 1x at the game image's size, then AMD FSR 1 (EASU
// upscale to the image's size in the window, RCAS sharpen) when it is smaller than its place in the window, as
// metal.m does with MetalFX. Each pass: a fullscreen triangle into an RGBA8 image (gamma-encoded, like the input);
// up to three inputs (bindings 0-2), sampled linear / clamp.
static VkPipelineLayout post_layout;
static VkDescriptorSetLayout post_set_layout;

static void post_layout_init(void) {  // (post passes and depth_upsample_draw: up to three inputs, 32 bytes of constants)
    if (post_layout) return;
    VkDescriptorSetLayoutBinding b[6];
    for (uint32_t i = 0; i < 6; i++)
        b[i] = (VkDescriptorSetLayoutBinding){i, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, NULL};
    VkDescriptorSetLayoutCreateInfo li = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, .bindingCount = 6, .pBindings = b};
    VK_CHECK(vkCreateDescriptorSetLayout(g_vk.dev, &li, NULL, &post_set_layout));
    VkPushConstantRange r = {VK_SHADER_STAGE_FRAGMENT_BIT, 0, 64};
    VkPipelineLayoutCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .setLayoutCount = 1,
                                     .pSetLayouts = &post_set_layout, .pushConstantRangeCount = 1, .pPushConstantRanges = &r};
    VK_CHECK(vkCreatePipelineLayout(g_vk.dev, &ci, NULL, &post_layout));
}

// kind: 0 a plain post pass; 1 SMAA edges also writing stencil 1 where they draw, 2 SMAA weights only where the
// stencil is 1 (g_vk.smaa_stencil; dsfmt: the stencil format)
static VkPipeline post_pipeline_kind(const char *fs, int kind, VkFormat dsfmt) {
    static struct { const char *fs; int kind; VkFormat f; VkPipeline p; } cache[32];
    for (int i = 0; i < 32; i++) if (cache[i].p && cache[i].fs == fs && cache[i].kind == kind && cache[i].f == dsfmt) return cache[i].p;
    post_layout_init();
    VkPipelineShaderStageCreateInfo stages[2] = {
        {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_VERTEX_BIT,
         .module = vk_builtin_shader("post.vert"), .pName = "main"},
        {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_FRAGMENT_BIT,
         .module = vk_builtin_shader(fs), .pName = "main"}};
    VkPipelineVertexInputStateCreateInfo vi = {.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
    VkPipelineInputAssemblyStateCreateInfo ia = {.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,
                                                 .topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST};
    VkPipelineViewportStateCreateInfo vs = {.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO, .viewportCount = 1, .scissorCount = 1};
    VkPipelineRasterizationStateCreateInfo rs = {.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO,
                                                 .polygonMode = VK_POLYGON_MODE_FILL, .lineWidth = 1};
    VkPipelineMultisampleStateCreateInfo ms = {.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO,
                                               .rasterizationSamples = VK_SAMPLE_COUNT_1_BIT};
    VkPipelineColorBlendAttachmentState cba = {.colorWriteMask = 0xF};
    VkPipelineColorBlendStateCreateInfo cb = {.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO, .attachmentCount = 1,
                                              .pAttachments = &cba};
    VkDynamicState dyn[3] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
    uint32_t ndyn = 2;
    fullscreen_vertex_dyn(dyn, &ndyn, 3);
    VkPipelineDynamicStateCreateInfo dy = {.sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO, .dynamicStateCount = ndyn, .pDynamicStates = dyn};
    VkFormat fmt = (!strncmp(fs,"flow_",5) && strcmp(fs,"flow_warp.frag") && strcmp(fs,"flow_sharp.frag")) || !strcmp(fs,"movie_dense.frag")
                 ? VK_FORMAT_R16G16B16A16_SFLOAT : VK_FORMAT_R8G8B8A8_UNORM;
    VkPipelineRenderingCreateInfo ri = {.sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO, .colorAttachmentCount = 1,
                                        .pColorAttachmentFormats = &fmt};
    VkPipelineDepthStencilStateCreateInfo ds = {.sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
    if (kind == 1 || kind == 2) {
        ri.stencilAttachmentFormat = dsfmt;
        VkStencilOpState so = {.failOp = VK_STENCIL_OP_KEEP, .passOp = kind == 1 ? VK_STENCIL_OP_REPLACE : VK_STENCIL_OP_KEEP,
                               .depthFailOp = VK_STENCIL_OP_KEEP, .compareOp = kind == 1 ? VK_COMPARE_OP_ALWAYS : VK_COMPARE_OP_EQUAL,
                               .compareMask = 0xFF, .writeMask = kind == 1 ? 0xFF : 0, .reference = 1};
        ds.stencilTestEnable = VK_TRUE;
        ds.front = ds.back = so;
    }
    VkGraphicsPipelineCreateInfo pi = {.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, .pNext = &ri, .stageCount = 2,
                                       .pStages = stages, .pVertexInputState = &vi, .pInputAssemblyState = &ia, .pViewportState = &vs,
                                       .pRasterizationState = &rs, .pMultisampleState = &ms, .pDepthStencilState = &ds,
                                       .pColorBlendState = &cb, .pDynamicState = &dy, .layout = post_layout};
    VkPipeline p;
    VK_CHECK(vkCreateGraphicsPipelines(g_vk.dev, g_vk.pcache, 1, &pi, NULL, &p));
    for (int i = 0; i < 32; i++) if (!cache[i].p) { cache[i].fs = fs; cache[i].kind = kind; cache[i].f = dsfmt; cache[i].p = p; break; }
    return p;
}

// Post image `i` at w x h (RGBA8, kept until the size changes). 0, 1: SMAA edges / weights, 2: SMAA output,
// 3, 4: FSR EASU / RCAS.
static TexBackend *post_image_fmt(int i, uint32_t w, uint32_t h, VkFormat fmt) {
    static TexBackend img[32];
    TexBackend *d = &img[i];
    if (d->image && (d->width != w || d->height != h || d->format != fmt)) {
        vk_views_forget(d);
        vk_defer_image(d->image, d->mem);
        d->image = VK_NULL_HANDLE;
        d->mem = VK_NULL_HANDLE;
    }
    if (!d->image) {
        VkImageCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D,
                                .format = fmt, .extent = {w, h, 1}, .mipLevels = 1, .arrayLayers = 1,
                                .samples = VK_SAMPLE_COUNT_1_BIT, .tiling = VK_IMAGE_TILING_OPTIMAL,
                                .usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT};
        VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE};
        VK_CHECK(vmaCreateImage(g_vk.vma, &ci, &ai, &d->image, &d->mem, NULL));
        d->format = fmt; d->width = w; d->height = h; d->depth = 1; d->layers = 1; d->levels = 1;
        d->samples = 1; d->aspect = VK_IMAGE_ASPECT_COLOR_BIT; d->base_type = VK_IMAGE_VIEW_TYPE_2D;
        vk_image_init_layout(vk_cmd(), d->image, d->aspect);
    }
    return d;
}

static TexBackend *post_image(int i, uint32_t w, uint32_t h) {
    return post_image_fmt(i,w,h,VK_FORMAT_R8G8B8A8_UNORM);
}
static VkImageView post_view(TexBackend *d) {
    static const VkComponentMapping id = {0};
    return vk_image_view(d, VK_IMAGE_VIEW_TYPE_2D, d->format, 0, 1, 0, 1, id, VK_IMAGE_ASPECT_COLOR_BIT);
}

// SMAA's lookup textures (runtime/nvn/smaa_data.c): 0 = area (160 x 560 R8G8), 1 = search (64 x 16 R8), uploaded once.
static VkImageView smaa_lut(int i) {
    static TexBackend t[2];
    TexBackend *d = &t[i];
    if (!d->image) {
        extern const unsigned char *smaa_area_tex(void);
        extern const unsigned char *smaa_search_tex(void);
        uint32_t w = i ? 64 : 160, h = i ? 16 : 560, bpp = i ? 1 : 2;
        VkFormat f = i ? VK_FORMAT_R8_UNORM : VK_FORMAT_R8G8_UNORM;
        VkImageCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D, .format = f,
                                .extent = {w, h, 1}, .mipLevels = 1, .arrayLayers = 1, .samples = VK_SAMPLE_COUNT_1_BIT,
                                .tiling = VK_IMAGE_TILING_OPTIMAL, .usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT};
        VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE};
        VK_CHECK(vmaCreateImage(g_vk.vma, &ci, &ai, &d->image, &d->mem, NULL));
        d->format = f; d->width = w; d->height = h; d->depth = 1; d->layers = 1; d->levels = 1;
        d->samples = 1; d->aspect = VK_IMAGE_ASPECT_COLOR_BIT; d->base_type = VK_IMAGE_VIEW_TYPE_2D;
        VkCommandBuffer cb = vk_cmd();
        vk_image_init_layout(cb, d->image, d->aspect);
        VkSpan s = vk_transient_copy(i ? smaa_search_tex() : smaa_area_tex(), (uint64_t)w * h * bpp, 16);
        VkBufferImageCopy c = {.bufferOffset = s.off, .imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .imageExtent = {w, h, 1}};
        rec_CmdCopyBufferToImage(cb, s.buf, d->image, VK_IMAGE_LAYOUT_GENERAL, 1, &c);
    }
    return post_view(d);
}

// One post pass (outside the window image's rendering): srcs (bindings 0..n-1) -> dst, fragment shader `fs`.
// clear: start from zero (SMAA's edge pass only writes edge pixels; its weights / output read them).
// post_area_w / _h (> 0): only that top-left part of dst (Dynamic resolution: the contents' part)
static uint32_t post_area_w, post_area_h;
// (g_vk.smaa_stencil) a stencil image at w x h for SMAA's edge mask (kept until the size changes; NULL: none usable)
static TexBackend *smaa_stencil_image(VkCommandBuffer cb, uint32_t w, uint32_t h) {
    static TexBackend img;
    static bool unusable;
    TexBackend *d = &img;
    if (unusable) return NULL;
    if (d->image && (d->width != w || d->height != h)) {
        vk_views_forget(d);
        vk_defer_image(d->image, d->mem);
        d->image = VK_NULL_HANDLE;
        d->mem = VK_NULL_HANDLE;
    }
    if (!d->image) {
        static const VkFormat cand[3] = {VK_FORMAT_S8_UINT, VK_FORMAT_D24_UNORM_S8_UINT, VK_FORMAT_D32_SFLOAT_S8_UINT};
        VkFormat f = VK_FORMAT_UNDEFINED;
        for (int i = 0; i < 3 && !f; i++) {
            VkFormatProperties fp;
            vkGetPhysicalDeviceFormatProperties(g_vk.phys, cand[i], &fp);
            if (fp.optimalTilingFeatures & VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT) f = cand[i];
        }
        if (!f) { unusable = true; LOG("[vk] SMAA stencil: no stencil format, off\n"); return NULL; }
        VkImageCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D, .format = f,
                                .extent = {w, h, 1}, .mipLevels = 1, .arrayLayers = 1, .samples = VK_SAMPLE_COUNT_1_BIT,
                                .tiling = VK_IMAGE_TILING_OPTIMAL, .usage = VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT};
        VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE};
        if (vmaCreateImage(g_vk.vma, &ci, &ai, &d->image, &d->mem, NULL) != VK_SUCCESS) { d->image = VK_NULL_HANDLE; return NULL; }
        d->format = f; d->width = w; d->height = h; d->depth = 1; d->layers = 1; d->levels = 1; d->samples = 1;
        d->aspect = f == VK_FORMAT_S8_UINT ? VK_IMAGE_ASPECT_STENCIL_BIT : VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT;
        d->base_type = VK_IMAGE_VIEW_TYPE_2D;
        vk_image_init_layout(cb, d->image, d->aspect);
        LOG("[vk] SMAA stencil image %ux%u format %d\n", w, h, f);
    }
    return d;
}

static void post_pass_ex(VkCommandBuffer cb, const char *fs, const VkImageView *srcs, int n, TexBackend *dst, const float pc[8],
                         bool clear, TexBackend *sten, int kind);
static void post_pass(VkCommandBuffer cb, const char *fs, const VkImageView *srcs, int n, TexBackend *dst, const float pc[8],
                      bool clear) {
    post_pass_ex(cb, fs, srcs, n, dst, pc, clear, NULL, 0);
}
// sten / kind (g_vk.smaa_stencil): kind 1 clears sten and writes 1 where the pass draws, kind 2 draws only there
static void post_pass_ex(VkCommandBuffer cb, const char *fs, const VkImageView *srcs, int n, TexBackend *dst, const float pc[8],
                         bool clear, TexBackend *sten, int kind) {
    if (!sten) kind = 0;
    uint32_t aw = post_area_w && post_area_w < dst->width ? post_area_w : dst->width;
    uint32_t ah = post_area_h && post_area_h < dst->height ? post_area_h : dst->height;
    // (before the rendering begins: created inside it, the NVIDIA driver crashed)
    VkPipeline pipe = post_pipeline_kind(fs, kind, sten ? sten->format : VK_FORMAT_UNDEFINED);
    vk_full_barrier(cb);
    VkRenderingAttachmentInfo ca = {.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO, .imageView = post_view(dst),
                                    .imageLayout = VK_IMAGE_LAYOUT_GENERAL,
                                    .loadOp = clear ? VK_ATTACHMENT_LOAD_OP_CLEAR : VK_ATTACHMENT_LOAD_OP_DONT_CARE,
                                    .storeOp = VK_ATTACHMENT_STORE_OP_STORE};
    VkRenderingInfo ri = {.sType = VK_STRUCTURE_TYPE_RENDERING_INFO, .renderArea = {{0, 0}, {aw, ah}},
                          .layerCount = 1, .colorAttachmentCount = 1, .pColorAttachments = &ca};
    VkRenderingAttachmentInfo sa = {.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
    if (kind) {
        static const VkComponentMapping id = {0};
        sa.imageView = vk_image_view(sten, VK_IMAGE_VIEW_TYPE_2D, sten->format, 0, 1, 0, 1, id, sten->aspect);
        sa.imageLayout = VK_IMAGE_LAYOUT_GENERAL;
        sa.loadOp = kind == 1 ? VK_ATTACHMENT_LOAD_OP_CLEAR : VK_ATTACHMENT_LOAD_OP_LOAD;
        sa.storeOp = kind == 1 ? VK_ATTACHMENT_STORE_OP_STORE : VK_ATTACHMENT_STORE_OP_DONT_CARE;
        ri.pStencilAttachment = &sa;
    }
    rec_CmdBeginRendering(cb, &ri);
    VkDescriptorSet ds = vk_alloc_set(post_set_layout);
    VkDescriptorImageInfo ii[6];
    VkWriteDescriptorSet w[6];
    for (int i = 0; i < n; i++) {
        ii[i] = (VkDescriptorImageInfo){vk_default_sampler(true), srcs[i], VK_IMAGE_LAYOUT_GENERAL};
        w[i] = (VkWriteDescriptorSet){.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = ds, .dstBinding = (uint32_t)i,
                                      .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
                                      .pImageInfo = &ii[i]};
    }
    rec_UpdateDescriptorSets((uint32_t)n, w);
    rec_CmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe);
    rec_CmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, post_layout, 0, 1, &ds, 0, NULL);
    VkViewport vp = {0, 0, (float)dst->width, (float)dst->height, 0, 1};
    VkRect2D sc = {{0, 0}, {aw, ah}};  // (the viewport stays the whole image: gl_FragCoord is the pixel)
    rec_CmdSetViewport(cb, 0, 1, &vp);
    rec_CmdSetScissor(cb, 0, 1, &sc);
    uint32_t pc_size = !strcmp(fs,"flow_field.frag") || !strcmp(fs,"flow_warp.frag") ? 48 : 32;
    rec_CmdPushConstants(cb, post_layout, VK_SHADER_STAGE_FRAGMENT_BIT, 0, pc_size, pc);
    fullscreen_vertex_bind(cb);
    rec_CmdDraw(cb, 3, 1, 0, 0);
    rec_CmdEndRendering(cb);
}

// Depth copy that upsamples (copy_texture): a fullscreen draw writing bilinear depth (depthup.frag) into the destination
// rectangle; stencil is kept. Nearest copies (blit / via colour) made stairs of sloped ground when the guest-sized AO
// depth (textures.c tex_guest_sized_ao) comes from a scaled pyramid of lower resolution: dark horizontal lines in the
// game's ambient occlusion (issue #356, 25% in a window). A placeholder colour attachment, as game passes get on Intel
// (a depth-only pass crashed the UHD 630's driver). False: the copy falls back to the nearest paths.
static bool depth_upsample_draw(VkCommandBuffer cb, TexBackend *s, TexBackend *d, uint32_t slv, uint32_t sly, int sx, int sy,
                                int sw, int sh, uint32_t dlv, uint32_t dly, int dx, int dy, int dw, int dh) {
    if (s->samples != 1 || d->samples != 1 || sw <= 0 || sh <= 0 || dw <= 0 || dh <= 0) return false;
    static VkPipeline pipes[4];
    static VkFormat fmts[4];
    VkFormat df = d->format;
    bool sten = (d->aspect & VK_IMAGE_ASPECT_STENCIL_BIT) != 0;
    VkPipeline pipe = VK_NULL_HANDLE;
    int slot = -1;
    for (int i = 0; i < 4; i++) {
        if (pipes[i] && fmts[i] == df) { pipe = pipes[i]; break; }
        if (!pipes[i] && slot < 0) slot = i;
    }
    if (!pipe) {  // (before the rendering begins, as post_pass_ex)
        if (slot < 0) return false;
        post_layout_init();
        VkPipelineShaderStageCreateInfo stages[2] = {
            {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_VERTEX_BIT,
             .module = vk_builtin_shader("post.vert"), .pName = "main"},
            {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_FRAGMENT_BIT,
             .module = vk_builtin_shader("depthup.frag"), .pName = "main"}};
        VkPipelineVertexInputStateCreateInfo vi = {.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
        VkPipelineInputAssemblyStateCreateInfo ia = {.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,
                                                     .topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST};
        VkPipelineViewportStateCreateInfo vs = {.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO, .viewportCount = 1,
                                                .scissorCount = 1};
        VkPipelineRasterizationStateCreateInfo rs = {.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO,
                                                     .polygonMode = VK_POLYGON_MODE_FILL, .lineWidth = 1};
        VkPipelineMultisampleStateCreateInfo ms = {.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO,
                                                   .rasterizationSamples = VK_SAMPLE_COUNT_1_BIT};
        VkPipelineColorBlendAttachmentState cba = {.colorWriteMask = 0};
        VkPipelineColorBlendStateCreateInfo cbs = {.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO,
                                                   .attachmentCount = 1, .pAttachments = &cba};
        VkPipelineDepthStencilStateCreateInfo ds = {.sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO,
                                                    .depthTestEnable = VK_TRUE, .depthWriteEnable = VK_TRUE,
                                                    .depthCompareOp = VK_COMPARE_OP_ALWAYS};
        VkDynamicState dyn[3] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
        uint32_t ndyn = 2;
        fullscreen_vertex_dyn(dyn, &ndyn, 3);
        VkPipelineDynamicStateCreateInfo dy = {.sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO, .dynamicStateCount = ndyn,
                                               .pDynamicStates = dyn};
        VkFormat cf = VK_FORMAT_R8_UNORM;
        VkPipelineRenderingCreateInfo ri = {.sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO, .colorAttachmentCount = 1,
                                            .pColorAttachmentFormats = &cf, .depthAttachmentFormat = df,
                                            .stencilAttachmentFormat = sten ? df : VK_FORMAT_UNDEFINED};
        VkGraphicsPipelineCreateInfo pi = {.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, .pNext = &ri, .stageCount = 2,
                                           .pStages = stages, .pVertexInputState = &vi, .pInputAssemblyState = &ia,
                                           .pViewportState = &vs, .pRasterizationState = &rs, .pMultisampleState = &ms,
                                           .pDepthStencilState = &ds, .pColorBlendState = &cbs, .pDynamicState = &dy,
                                           .layout = post_layout};
        if (vkCreateGraphicsPipelines(g_vk.dev, g_vk.pcache, 1, &pi, NULL, &pipe) != VK_SUCCESS) return false;
        pipes[slot] = pipe; fmts[slot] = df;
        LOG("[vk] upsampling depth copies interpolate (format %d)\n", df);
    }
    static const VkComponentMapping id = {0};
    VkImageView src = vk_image_view(s, VK_IMAGE_VIEW_TYPE_2D, s->format, slv, 1, sly, 1, id, VK_IMAGE_ASPECT_DEPTH_BIT);
    VkImageView dst = vk_image_view(d, VK_IMAGE_VIEW_TYPE_2D, d->format, dlv, 1, dly, 1, id, d->aspect);
    uint32_t lw = level_extent(d->width, dlv), lh = level_extent(d->height, dlv);
    VkImageView col = vk_dummy_color_view(lw, lh, 1);
    if (!src || !dst || !col) return false;
    vk_full_barrier(cb);
    VkRenderingAttachmentInfo ca = {.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO, .imageView = col,
                                    .imageLayout = VK_IMAGE_LAYOUT_GENERAL, .loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE,
                                    .storeOp = VK_ATTACHMENT_STORE_OP_DONT_CARE};
    VkRenderingAttachmentInfo da = {.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO, .imageView = dst,
                                    .imageLayout = VK_IMAGE_LAYOUT_GENERAL, .loadOp = VK_ATTACHMENT_LOAD_OP_LOAD,
                                    .storeOp = VK_ATTACHMENT_STORE_OP_STORE};
    VkRenderingInfo ri = {.sType = VK_STRUCTURE_TYPE_RENDERING_INFO, .renderArea = {{dx, dy}, {(uint32_t)dw, (uint32_t)dh}},
                          .layerCount = 1, .colorAttachmentCount = 1, .pColorAttachments = &ca, .pDepthAttachment = &da,
                          .pStencilAttachment = sten ? &da : NULL};
    rec_CmdBeginRendering(cb, &ri);
    VkDescriptorSet set = vk_alloc_set(post_set_layout);
    VkDescriptorImageInfo ii = {vk_default_sampler(false), src, VK_IMAGE_LAYOUT_GENERAL};
    VkWriteDescriptorSet w = {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = set, .dstBinding = 0, .descriptorCount = 1,
                              .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, .pImageInfo = &ii};
    rec_UpdateDescriptorSets(1, &w);
    rec_CmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe);
    rec_CmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, post_layout, 0, 1, &set, 0, NULL);
    VkViewport vp = {(float)dx, (float)dy, (float)dw, (float)dh, 0, 1};
    VkRect2D sc = {{dx, dy}, {(uint32_t)dw, (uint32_t)dh}};
    rec_CmdSetViewport(cb, 0, 1, &vp);
    rec_CmdSetScissor(cb, 0, 1, &sc);
    float pc[8] = {(float)dx, (float)dy, (float)sw / (float)dw, (float)sh / (float)dh,
                   (float)sx, (float)sy, (float)(sx + sw - 1), (float)(sy + sh - 1)};
    rec_CmdPushConstants(cb, post_layout, VK_SHADER_STAGE_FRAGMENT_BIT, 0, 32, pc);
    fullscreen_vertex_bind(cb);
    rec_CmdDraw(cb, 3, 1, 0, 0);
    rec_CmdEndRendering(cb);
    ss_forget();  // (the next game draw binds its own pipeline and state)
    vk_full_barrier(cb);
    return true;
}

// The view the present samples: the game image, or its anti-aliased / upscaled version. ow x oh: the whole image's
// size in the window (its crop is drawn into the viewport).
static VkImageView post_process(VkCommandBuffer cb, TexBackend *b, float fx, float fy, double ow_d, double oh_d, bool *upscaled) {
    VkImageView v = raw_view(b);
    int aa_mode = __atomic_load_n(&g_settings.antialias, __ATOMIC_RELAXED);
    bool smaa = aa_mode == AA_SMAA, fxaa = aa_mode == AA_FXAA;
    uint32_t ow = (uint32_t)lround(ow_d), oh = (uint32_t)lround(oh_d);
    if (ow > 16384) ow = 16384;
    if (oh > 16384) oh = 16384;
    uint32_t cw = (uint32_t)lroundf(b->width * fx), ch = (uint32_t)lroundf(b->height * fy);  // (the contents' size)
    bool fsr = __atomic_load_n(&g_settings.upscaler, __ATOMIC_RELAXED) == UPSCALE_FSR1 && (ow > cw + 1 || oh > ch + 1);
    *upscaled = fsr;
    if (!smaa && !fxaa && !fsr) return v;
    extern void vk_frame_suspend(void);
    extern void vk_frame_resume(void);
    vk_frame_suspend();
    if (smaa) {  // SMAA 1x: luma edges -> blending weights -> neighbourhood blending
        float w = (float)b->width, h = (float)b->height;
        float m[8] = {1.0f / w, 1.0f / h, w, h};
        TexBackend *edges = post_image(0, b->width, b->height), *weights = post_image(1, b->width, b->height);
        TexBackend *out = post_image(2, b->width, b->height);
        // Dynamic resolution: only the contents' part, and 64 pixels past it (the edge searches reach 2 x 16 pixels, so
        // the contents' pixels never read past it) - the window step's cost then scales with the factor like the game's
        post_area_w = cw + 64, post_area_h = ch + 64;
        // (g_vk.smaa_stencil, integrated GPUs) the weights only where the edge pass found edges (its shader discards
        // the others), as SMAA's reference integration does with a stencil
        TexBackend *sten = g_vk.smaa_stencil ? smaa_stencil_image(cb, b->width, b->height) : NULL;
        VkImageView in[3] = {v};
        post_pass_ex(cb, "smaa_edge.frag", in, 1, edges, m, true, sten, 1);
        VkImageView wi[3] = {post_view(edges), smaa_lut(0), smaa_lut(1)};
        post_pass_ex(cb, "smaa_weight.frag", wi, 3, weights, m, true, sten, 2);
        VkImageView bi[3] = {v, post_view(weights)};
        post_pass(cb, "smaa_blend.frag", bi, 2, out, m, false);
        post_area_w = post_area_h = 0;
        v = post_view(out);
    }
    if (fxaa) {  // FXAA: one pass over the contents' part (SwitchRecomp PC Settings)
        float w = (float)b->width, h = (float)b->height;
        float m[8] = {1.0f / w, 1.0f / h, 0, 0, ((float)cw - 0.5f) / w, ((float)ch - 0.5f) / h};
        TexBackend *out = post_image(2, b->width, b->height);
        post_area_w = cw + 1, post_area_h = ch + 1;
        VkImageView in[3] = {v};
        post_pass(cb, "fxaa.frag", in, 1, out, m, false);
        post_area_w = post_area_h = 0;
        v = post_view(out);
    }
    if (fsr) {
        float iw = (float)cw, ih = (float)ch;  // (EASU fetches texels of the contents: a larger texture needs no uv scale)
        TexBackend *e = post_image(3, ow, oh);
        float pe[8] = {iw / ow, ih / oh, 0.5f * iw / ow - 0.5f, 0.5f * ih / oh - 0.5f, iw, ih};
        VkImageView ei[3] = {v};
        post_pass(cb, "easu.frag", ei, 1, e, pe, false);
        v = post_view(e);
        extern int g_opt_fsr_sharpening;
        int sharpening = __atomic_load_n(&g_opt_fsr_sharpening, __ATOMIC_RELAXED);
        if (sharpening > 0) {
            TexBackend *r = post_image(4, ow, oh);
            float pr[8] = {exp2f(-(100 - sharpening) / 100.0f), 0, 0, 0, (float)ow, (float)oh};
            VkImageView ri_[3] = {v};
            post_pass(cb, "rcas.frag", ri_, 1, r, pr, false);
            v = post_view(r);
        }
    }
    vk_full_barrier(cb);
    vk_frame_resume();
    {
        static uint32_t piw, pih, pow_, poh;
        static int psm = -1, pfs = -1;
        if (b->width != piw || b->height != pih || ow != pow_ || oh != poh || smaa != psm || fsr != pfs)
            LOG("[post] %ux%u%s%s -> %ux%u\n", b->width, b->height, smaa ? " smaa" : "", fsr ? " fsr1" : "", ow, oh);
        piw = b->width; pih = b->height; pow_ = ow; poh = oh; psm = smaa; pfs = fsr;
    }
    return v;
}

// Inside the window image's rendering (device.c vk_frame_begin): the game image into (vx, vy, vw, vh).
#include "movie_flow.inc"

void vk_present_draw(VkCommandBuffer cb, TexBackend *b, float vx, float vy, float vw, float vh, const float pv[8]) {
    if (!b || !b->image || (b->aspect & ~VK_IMAGE_ASPECT_COLOR_BIT)) return;
    b = vk_movie_flow(cb,b);
    // Dynamic: the image occupies the top-left part of the texture; FSR maps that part to its whole output, otherwise
    // the present samples the part
    float fx = b->scalable && b->ax > 0 ? b->sx / b->ax : 1, fy = b->scalable && b->ay > 0 ? b->sy / b->ay : 1;
    bool upscaled = false;
    VkImageView src = post_process(cb, b, fx, fy, pv[6] > 0 ? vw / pv[6] : vw, pv[7] > 0 ? vh / pv[7] : vh, &upscaled);
    float pvc[8];
    memcpy(pvc, pv, sizeof pvc);
    if (!upscaled) { pvc[4] *= fx; pvc[5] *= fy; pvc[6] *= fx; pvc[7] *= fy; }
    pv = pvc;
    VkPipeline p = present_pipeline(g_vk.sc_format);
    VkDescriptorSet ds = vk_alloc_set(present_set_layout);
    VkDescriptorImageInfo ii = {vk_default_sampler(true), src, VK_IMAGE_LAYOUT_GENERAL};
    VkWriteDescriptorSet w = {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = ds, .dstBinding = 0, .descriptorCount = 1,
                              .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, .pImageInfo = &ii};
    rec_UpdateDescriptorSets(1, &w);
    rec_CmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, p);
    rec_CmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, present_layout, 0, 1, &ds, 0, NULL);
    VkViewport vp = {vx, vy, vw, vh, 0, 1};
    rec_CmdSetViewport(cb, 0, 1, &vp);
    float pc[12];
    memcpy(pc, pv, 32);
    screen_filter_params(pc + 8);
    rec_CmdPushConstants(cb, present_layout, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, 48, pc);
    fullscreen_vertex_bind(cb);
    rec_CmdDraw(cb, 3, 1, 0, 0);
    VkViewport full = {0, 0, (float)g_vk.sc_extent.width, (float)g_vk.sc_extent.height, 0, 1};
    rec_CmdSetViewport(cb, 0, 1, &full);
}

// Screenshot of a game texture (presented crop applied to build/frame_* shots), via the present shader into RGBA8.
// Only the part its contents occupy (Dynamic resolution: the top-left part; the rest holds older frames).
void renderer_save_texture_tex(TexBackend *b, const char *path) {
    if (!b || !b->image || (b->aspect & ~VK_IMAGE_ASPECT_COLOR_BIT)) return;
    extern const float *vk_shot_crop(void);
    float crop[4] = {0, 0, 1, 1};
    if (strstr(path, "frame_")) memcpy(crop, vk_shot_crop(), sizeof crop);
    float fx = (float)content_extent((int)b->width, b->scalable, b->sx, b->ax) / (float)b->width;
    float fy = (float)content_extent((int)b->height, b->scalable, b->sy, b->ay) / (float)b->height;
    crop[0] *= fx; crop[1] *= fy; crop[2] *= fx; crop[3] *= fy;
    uint32_t w = (uint32_t)(b->width * crop[2]), h = (uint32_t)(b->height * crop[3]);
    if (!w || !h) return;
    vk_end_pass();
    VkImage img;
    VmaAllocation mem;
    VkImageCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D, .format = VK_FORMAT_R8G8B8A8_UNORM,
                            .extent = {w, h, 1}, .mipLevels = 1, .arrayLayers = 1, .samples = VK_SAMPLE_COUNT_1_BIT,
                            .tiling = VK_IMAGE_TILING_OPTIMAL, .usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT};
    VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE};
    VK_CHECK(vmaCreateImage(g_vk.vma, &ci, &ai, &img, &mem, NULL));
    VkCommandBuffer cb = vk_cmd();
    vk_full_barrier(cb);
    vk_image_init_layout(cb, img, VK_IMAGE_ASPECT_COLOR_BIT);
    VkImageViewCreateInfo vci = {.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .image = img, .viewType = VK_IMAGE_VIEW_TYPE_2D,
                                 .format = VK_FORMAT_R8G8B8A8_UNORM, .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
    VkImageView tv;
    VK_CHECK(vkCreateImageView(g_vk.dev, &vci, NULL, &tv));
    VkRenderingAttachmentInfo ca = {.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO, .imageView = tv, .imageLayout = VK_IMAGE_LAYOUT_GENERAL,
                                    .loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR, .storeOp = VK_ATTACHMENT_STORE_OP_STORE};
    VkRenderingInfo ri = {.sType = VK_STRUCTURE_TYPE_RENDERING_INFO, .renderArea = {{0, 0}, {w, h}}, .layerCount = 1,
                          .colorAttachmentCount = 1, .pColorAttachments = &ca};
    rec_CmdBeginRendering(cb, &ri);
    VkPipeline p = present_pipeline(VK_FORMAT_R8G8B8A8_UNORM);
    VkDescriptorSet ds = vk_alloc_set(present_set_layout);
    VkDescriptorImageInfo ii = {vk_default_sampler(true), raw_view(b), VK_IMAGE_LAYOUT_GENERAL};
    VkWriteDescriptorSet wr = {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = ds, .dstBinding = 0, .descriptorCount = 1,
                               .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, .pImageInfo = &ii};
    rec_UpdateDescriptorSets(1, &wr);
    rec_CmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, p);
    rec_CmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, present_layout, 0, 1, &ds, 0, NULL);
    VkViewport vp = {0, 0, (float)w, (float)h, 0, 1};
    VkRect2D sc = {{0, 0}, {w, h}};
    rec_CmdSetViewport(cb, 0, 1, &vp);
    rec_CmdSetScissor(cb, 0, 1, &sc);
    float pv[12] = {renderer_origin_lower_left() && !strstr(path, "window") ? 1.0f : 0.0f, 0, 0, 0, crop[0], crop[1], crop[2], crop[3]};
    if (strstr(path, "frame_")) screen_filter_params(pv + 8);  // (shots of the game image: as shown)
    rec_CmdPushConstants(cb, present_layout, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, 48, pv);
    fullscreen_vertex_bind(cb);
    rec_CmdDraw(cb, 3, 1, 0, 0);
    rec_CmdEndRendering(cb);
    vk_full_barrier(cb);
    VkSpan out = vk_readback((uint64_t)w * h * 4);
    VkBufferImageCopy c = {.bufferOffset = out.off, .imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .imageExtent = {w, h, 1}};
    rec_CmdCopyImageToBuffer(cb, img, VK_IMAGE_LAYOUT_GENERAL, out.buf, 1, &c);
    renderer_flush();
    vk_save_png(path, out.ptr, w, h);
    vkDestroyImageView(g_vk.dev, tv, NULL);
    vmaDestroyImage(g_vk.vma, img, mem);
}

// ================================================================== executor (renderer.m exec_list)
static void exec_list(uint64_t handle, int depth) {
    uint64_t p = handle;
    // (MUA3 per-player button prompts) a HUD's set tag (cmdbuf.c icons_draw) belongs to the list that bound it: a
    // list that draws with what an earlier one left bound (the pause menu) gets the game's own texture, not the last
    // HUD's copy (it showed player 2's icons now and then)
    for (int s = 0; s < 6; s++) for (int k = 0; k < 32; k++) st.tex[s][k] &= ~(3ull << 56);
    for (int guard = 0; guard < 10000000; guard++) {
        CmdRec *r = (CmdRec *)swr_las_pointer(p);
        void *x = r->extra;
        if (r->op < CMD_COUNT) op_counts[r->op]++;
        // (clear fold) pending clears begin their pass before any other command: they never outlive the run of clears
        // (scissors / viewports between them aside) - a pending clear left until later was applied after the targets
        // were remade at a resolution change (a crash in the driver) and out of order (distant trees drawn wrong)
        if (pend_any() && r->op != CMD_CLEAR_COLOR && r->op != CMD_CLEAR_DEPTH_STENCIL && r->op != CMD_SET_SCISSORS &&
            r->op != CMD_SET_VIEWPORTS)
            begin_pass();
        switch (r->op) {
        case CMD_END: return;
        case CMD_JUMP: p = r->x[0]; continue;
        case CMD_CALL: {
            const uint64_t *h = x;
            for (uint64_t i = 0; i < r->x[0] && depth < 8; i++) exec_list(h[i], depth + 1);
            break;
        }
        case CMD_BIND_PROGRAM: st.program = las_compose((NvnProgram *)(uintptr_t)r->x[0], (uint32_t)r->x[1]); break;
        case CMD_BIND_BLEND: { uint8_t *b = x; memcpy(st.blend[b[0] & 7], b, 8); break; }
        case CMD_BIND_CHANNEL_MASK: memcpy(&st.channel_mask, x, 4); break;
        case CMD_BIND_COLOR: memcpy(st.color_state, x, 4); break;
        case CMD_BIND_DEPTH_STENCIL: memcpy(st.ds, x, 8); break;
        case CMD_BIND_MULTISAMPLE: memcpy(st.ms, x, 0x18); break;
        case CMD_BIND_POLYGON: memcpy(st.poly, x, 4); break;
        case CMD_BIND_VERTEX_ATTRIB:
            st.nattrib = (int)r->x[0] > 16 ? 16 : (int)r->x[0];
            memcpy(st.attrib, x, st.nattrib * 4);
            break;
        case CMD_BIND_VERTEX_STREAM:
            st.nstream = (int)r->x[0] > 16 ? 16 : (int)r->x[0];
            memcpy(st.stream, x, st.nstream * 8);
            break;
        case CMD_BIND_VERTEX_BUFFERS:
            for (uint64_t i = 0; i < r->x[1] && r->x[0] + i < 16; i++) memcpy(&st.vbuf[r->x[0] + i], (uint8_t *)x + i * 16, 16);
            break;
        case CMD_BIND_UNIFORM_BUFFERS:
            for (uint64_t i = 0; i < r->x[2] && r->x[1] + i < 18 && r->x[0] < 6; i++)
                memcpy(&st.ubuf[r->x[0]][r->x[1] + i], (uint8_t *)x + i * 16, 16);
            break;
        case CMD_BIND_STORAGE_BUFFERS:
            for (uint64_t i = 0; i < r->x[2] && r->x[1] + i < 16 && r->x[0] < 6; i++)
                memcpy(&st.sbuf[r->x[0]][r->x[1] + i], (uint8_t *)x + i * 16, 16);
            break;
        case CMD_BIND_TEXTURES:
            for (uint64_t i = 0; i < r->x[2] && r->x[1] + i < 32 && r->x[0] < 6; i++)
                memcpy(&st.tex[r->x[0]][r->x[1] + i], (uint8_t *)x + i * 8, 8);
            break;
        case CMD_BIND_IMAGES:
            for (uint64_t i = 0; i < r->x[2] && r->x[1] + i < 8 && r->x[0] < 6; i++)
                memcpy(&st.img[r->x[0]][r->x[1] + i], (uint8_t *)x + i * 8, 8);
            break;
        case CMD_SET_TEXTURE_POOL: st.tpool = (NvnDescPool *)(uintptr_t)r->x[0]; break;
        case CMD_SET_SAMPLER_POOL: st.spool = (NvnDescPool *)(uintptr_t)r->x[0]; break;
        case CMD_SET_RENDER_TARGETS: {
            const struct { uint64_t tex[8]; NvnTextureView views[8]; uint8_t has_view[8]; uint64_t depth;
                           NvnTextureView dview; uint8_t has_dview; } *rt = x;
            RtState prev = st.rt;  // the same targets again: keep the pass (a restart = full barrier + reload)
            memset(&st.rt, 0, sizeof st.rt);
            st.rt.ncolor = (int)r->x[0] > 8 ? 8 : (int)r->x[0];
            for (int i = 0; i < st.rt.ncolor; i++) {
                st.rt.color[i] = (NvnTexture *)(uintptr_t)rt->tex[i];
                st.rt.cview[i] = rt->views[i];
                st.rt.has_cview[i] = rt->has_view[i];
            }
            st.rt.depth = (NvnTexture *)(uintptr_t)rt->depth;
            st.rt.dview = rt->dview;
            st.rt.has_dview = rt->has_dview;
            static int always = -1;
            if (always < 0) always = getenv("LARECOMP_VK_PASS_RESTART") != NULL;
            bool changed = always || memcmp(&prev, &st.rt, sizeof prev);
            if (changed && pend_any()) {  // (clear fold) the old targets' pending clears first
                RtState nw = st.rt;
                st.rt = prev;
                vk_end_pass();
                st.rt = nw;
            }
            if (changed) st.rt_dirty = true;
            break;
        }
        case CMD_SET_VIEWPORTS:
            for (uint64_t i = 0; i < r->x[1] && r->x[0] + i < 16; i++) memcpy(st.viewport[r->x[0] + i], (uint8_t *)x + i * 16, 16);
            break;
        case CMD_SET_SCISSORS:
            for (uint64_t i = 0; i < r->x[1] && r->x[0] + i < 16; i++) memcpy(st.scissor[r->x[0] + i], (uint8_t *)x + i * 16, 16);
            break;
        case CMD_SET_DEPTH_RANGES:
            for (uint64_t i = 0; i < r->x[1] && r->x[0] + i < 16; i++) memcpy(st.depth_range[r->x[0] + i], (uint8_t *)x + i * 8, 8);
            break;
        case CMD_SET_BLEND_COLOR: memcpy(st.blend_color, x, 16); break;
        case CMD_SET_STENCIL: {
            int face = (int)r->x[0];
            for (int f = 0; f < 2; f++) {
                if (!(face & (1 << f))) continue;
                if (r->x[6] == 0) st.stencil_ref[f] = (uint32_t)r->x[1];
                else if (r->x[6] == 1) st.stencil_mask[f] = (uint32_t)r->x[1];
                else st.stencil_vmask[f] = (uint32_t)r->x[1];
            }
            break;
        }
        case CMD_SET_POLYGON_OFFSET: memcpy(st.poly_offset, r->f, sizeof st.poly_offset); break;
        case CMD_SET_ALPHA_REF: st.alpha_ref = r->f[0]; break;
        case CMD_SET_PRIMITIVE_RESTART: st.prim_restart = r->x[0] != 0; st.restart_index = (uint32_t)r->x[1]; break;
        case CMD_SET_COPY_STRIDES: st.copy_row_stride = r->x[0]; st.copy_image_stride = r->x[1]; break;
        case CMD_CLEAR_COLOR: {
            snap_reason = "clear-color"; snapshots_invalidate(NULL);
            int index = (int)r->x[0];
            if (getenv("LARECOMP_LOG_CLEARS") && index < st.rt.ncolor && st.rt.color[index])
                LOG("[cclear] frame %llu idx %d %ux%u f%#x mask %#x\n", (unsigned long long)renderer_present_count(), index,
                    st.rt.color[index]->width, st.rt.color[index]->height, st.rt.color[index]->format, (uint32_t)r->x[2]);
            if (ct_on() && index < st.rt.ncolor && st.rt.color[index])
                LOG("[ct] clear-color %p mask %#x sc %d %d %d %d\n", (void *)st.rt.color[index], (uint32_t)r->x[2], st.scissor[0][0], st.scissor[0][1],
                    st.scissor[0][2], st.scissor[0][3]);
            if (index < st.rt.ncolor && st.rt.color[index]) alias_before_write(st.rt.color[index], 0, "clear");
            if (index < st.rt.ncolor && st.rt.color[index]) clear(index, (int)r->x[5], x, (uint32_t)r->x[2], false, 0, false, 0, 0);
            break;
        }
        case CMD_CLEAR_TEXTURE: {
            // ClearTexture(cmd, texture, view, region, color, mask): a render-target clear of the texture alone (renderer.m)
            const struct { uint64_t tex; NvnTextureView view; uint8_t has_view; int32_t region[6]; float color[4]; } *ct = x;
            NvnTexture *t = (NvnTexture *)(uintptr_t)ct->tex;
            if (!t) break;
            snap_reason = "clear-texture"; snapshots_invalidate(NULL);
            alias_before_write(t, 0, "clear");
            RtState saved = st.rt;
            int32_t sc[4];
            memcpy(sc, st.scissor[0], sizeof sc);
            vk_end_pass();
            memset(&st.rt, 0, sizeof st.rt);
            st.rt.ncolor = 1;
            st.rt.color[0] = t;
            if (ct->has_view) { st.rt.cview[0] = ct->view; st.rt.has_cview[0] = 1; }
            st.rt_dirty = true;
            const int32_t *rg = ct->region;
            if (rg[3] > 0 && rg[4] > 0) { st.scissor[0][0] = rg[0]; st.scissor[0][1] = rg[1]; st.scissor[0][2] = rg[3]; st.scissor[0][3] = rg[4]; }
            else { st.scissor[0][0] = st.scissor[0][1] = 0; st.scissor[0][2] = st.scissor[0][3] = 16384; }
            clear(0, (int)r->x[6], ct->color, (uint32_t)r->x[4] ? (uint32_t)r->x[4] : 0xF, false, 0, false, 0, 0);
            vk_end_pass();
            st.rt = saved;
            memcpy(st.scissor[0], sc, sizeof sc);
            st.rt_dirty = true;
            break;
        }
        case CMD_CLEAR_DEPTH_STENCIL:
            snap_reason = "clear-depth"; snapshots_invalidate(NULL);
            if (ct_on() && st.rt.depth)
                LOG("[ct] clear-depth %p d%d s%d sc %d %d %d %d\n", (void *)st.rt.depth, r->x[0] != 0, r->x[2] != 0, st.scissor[0][0],
                    st.scissor[0][1], st.scissor[0][2], st.scissor[0][3]);
            if (st.rt.depth && naliases) {  // (copy aliases: which aspects of the depth target this clear replaces whole)
                NvnTexture *d = st.rt.depth;
                bool whole = st.scissor[0][0] <= 0 && st.scissor[0][1] <= 0 && (int64_t)st.scissor[0][0] + st.scissor[0][2] >= (int64_t)d->width &&
                             (int64_t)st.scissor[0][1] + st.scissor[0][3] >= (int64_t)d->height &&
                             !(st.rt.has_dview && (((st.rt.dview.setmask & 1) && st.rt.dview.base_level) ||
                                                   ((st.rt.dview.setmask & 2) && st.rt.dview.min_layer)));
                for (int i = 0; i < st.rt.ncolor; i++)  // (the clear covers the smallest attachment only)
                    if (st.rt.color[i] && (st.rt.color[i]->width < d->width || st.rt.color[i]->height < d->height)) whole = false;
                VkImageAspectFlags full = 0;
                if (whole && r->x[0] != 0) full |= VK_IMAGE_ASPECT_DEPTH_BIT;
                if (whole && renderer_format_has_stencil(d->format) && (r->x[2] & 0xFF) == 0xFF) full |= VK_IMAGE_ASPECT_STENCIL_BIT;
                if (!renderer_format_has_stencil(d->format)) full |= VK_IMAGE_ASPECT_STENCIL_BIT;
                if (ct_on())
                    LOG("[ct] alias clear %p full %#x (whole %d, x0 %llu x1 %#llx x2 %#llx, dview %d/%#x, ncolor %d)\n", (void *)d, full, whole,
                        (unsigned long long)r->x[0], (unsigned long long)r->x[1], (unsigned long long)r->x[2], st.rt.has_dview,
                        st.rt.dview.setmask, st.rt.ncolor);
                alias_before_write(d, full, "clear");
            }
            if (st.rt.depth) {
                bool has_stencil = renderer_format_has_stencil(st.rt.depth->format);
                clear(-1, 0, NULL, 0, r->x[0] != 0, r->f[0], has_stencil && r->x[2] != 0, (uint32_t)r->x[1], (uint32_t)r->x[2]);
            }
            break;
        case CMD_DISPATCH: dispatch_compute((uint32_t)r->x[0], (uint32_t)r->x[1], (uint32_t)r->x[2]); break;
        case CMD_DRAW_ARRAYS: draw(r, false); break;
        case CMD_DRAW_ELEMENTS: las_gs_prepare(r); las_gs_emulate(r); draw(r, true); break;
        case CMD_DRAW_ELEMENTS_INDIRECT: las_draw_elements_indirect(r); break;
        case CMD_DRAW_ARRAYS_INDIRECT: las_draw_arrays_indirect(r); break;
        case CMD_UPDATE_UNIFORM_BUFFER:
            memcpy(swr_las_pointer(r->x[0] + r->x[2]), x, r->x[3]);
            guest_copy_flush();  // (cbuf copies shared within the submission are stale now)
            break;
        case CMD_FENCE_SYNC: {
            static int fence_flush = -1;
            if (fence_flush < 0) fence_flush = getenv("LARECOMP_FENCE_FLUSH") ? 1 : 0;
            if (fence_flush) renderer_flush();
            extern void nvn_sync_set_seq(uint64_t guest, uint64_t seq);
            if (r->x[1]) nvn_sync_set_seq(r->x[1], renderer_fence_seq());
            break;
        }
        case CMD_REPORT_COUNTER: {
            // The game times its GPU work with these (two per frame) and drops to 30 fps when that looks slow: the
            // host clock now, replaced by the GPU's time at this point once the submission is done (cq_resolve).
            uint64_t *out = (uint64_t *)swr_las_pointer(r->x[1]);
            uint32_t type = (uint32_t)r->x[0];
            static uint32_t seen;
            if (type < 32 && !(seen & (1u << type))) { seen |= 1u << type; LOG("[nvn] ReportCounter type %u\n", type); }
            int mode = vk_counter_mode();
            static uint64_t frame_seen = ~0ull, frame_ts;
            extern uint64_t vk_frame_counter(void);
            if (mode == 1 && vk_frame_counter() != frame_seen) { frame_seen = vk_frame_counter(); frame_ts = ns_to_gpu_ticks(plat_now_ns()); }
            if (!out) break;
            out[0] = 0;
            out[1] = mode == 1 ? frame_ts : mode == 3 ? SDL_GetTicksNS() : ns_to_gpu_ticks(plat_now_ns());  // (3 legacy: ns, the old bug)
            static uint64_t *prev_out;  // (frame pacing: the pair's start)
            // (overlap) the game reads this pair before its GPU work is done: the end counter reports the latest
            // completed pair's GPU span after this pair's start (the frame before, as a frame-late measurement)
            if (mode == 2 && overlap_on() && prev_out && out - prev_out == 2) out[1] = prev_out[1] + atomic_load(&g_last_gpu_frame_ticks);
            if (mode == 0 || mode == 2) out[1] = pace_end_counter(prev_out, out, out[1]);
            prev_out = out;
            {   // (test) LARECOMP_TEST_COUNTER_DELAY_MS=<ms>: stall the host after a frame's first counter - a slow CPU
                static double delay = -1;
                static uint64_t delayed_frame = ~0ull;
                if (delay < 0) delay = getenv("LARECOMP_TEST_COUNTER_DELAY_MS") ? atof(getenv("LARECOMP_TEST_COUNTER_DELAY_MS")) : 0;
                if (delay > 0 && vk_frame_counter() != delayed_frame) {
                    delayed_frame = vk_frame_counter();
                    SDL_DelayPrecise((Uint64)(delay * 1e6));
                }
            }
            if (mode == 2 && type == 0) {  // (type 0: timestamp)
                VkCommandBuffer cb = vk_cmd();  // (first: may begin the buffer, which resets the slot's queries)
                CounterQ *q = &cq[cur_sub];
                pthread_mutex_lock(&cq_lock);
                if (q->pool && q->n < CQ_MAX) {
                    rec_CmdWriteTimestamp2(cb, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, q->pool, q->n);
                    q->out[q->n++] = out;
                }
                pthread_mutex_unlock(&cq_lock);
            }
            break;
        }
        case CMD_COPY_TEXTURE_TO_TEXTURE: { const TexRefRec *t = x; copy_texture(&t[0], &t[1], r->x[6]); break; }
        case CMD_DOWNSAMPLE: { const TexRefRec *t = x; copy_texture(&t[0], &t[1], 1); break; }
        case CMD_COPY_BUFFER_TO_TEXTURE: copy_buffer_to_texture(r->x[0], x); break;
        case CMD_COPY_TEXTURE_TO_BUFFER: copy_texture_to_buffer(x, r->x[3]); break;
        case CMD_COPY_BUFFER_TO_BUFFER:
            wait_why = "buffer -> buffer copy";
            renderer_flush();
            memmove(swr_las_pointer(r->x[1]), swr_las_pointer(r->x[0]), r->x[2]);
            break;
        default: break;
        }
        p += r->size;
    }
}

void backend_execute(uint64_t handle) {
    PROF_T0();
    exec_list(handle, 0);
    PROF_ADD(prof_exec);
    if (prof) cum_exec += SDL_GetTicksNS() - prof_t0_;
    static int sync_submit = -1;
    if (sync_submit < 0) sync_submit = getenv("LARECOMP_SYNC_SUBMIT") ? 1 : 0;
    if (sync_submit) renderer_flush();
    else renderer_submit();
}
