/*
 * Paging: programs' memory in frames (4 KiB by default) with RAM a cache of it, and a
 * page store the platform gives for the rest. The interpreter moves frames
 * through the pager here; the kernel decides which frame leaves RAM (CLOCK:
 * the first one not touched since the hand last passed it) and keeps the
 * promise that every frame a program was given has a slot to go to.
 *
 * The interpreter names a frame by its memory and index; which slot holds
 * its copy is this file's, in a table of the frames stored (not of every
 * frame a memory has), so its RAM grows with what the stores hold.
 * A frame keeps its slot once stored, so a frame that came back and was
 * only read leaves RAM again without a write; only dirty frames are written.
 * Those go like a log: each to the next free slot after the last one
 * written, freeing the slot it had, so the store sees writes one after
 * another (what SD cards and flash do fastest) instead of all over it.
 *
 * A store that reads in the background lets a program that touched a
 * stored frame wait for it while the others run: the read is noted here,
 * the store says when it ends (os_page_read_done, from anywhere), and the
 * scheduler hands the frame over and wakes the program (os_page_poll).
 * A store that writes in the background takes dirty frames on their way
 * out the same way: nobody waits, and a frame's RAM goes when its write
 * ends (os_page_write_done). Frames being written do not count against
 * the RAM budget, but at most OS_PAGE_MAX_WRITES are.
 *
 * Several stores (docs/decisions.md, 10) share one space of slots: each
 * store's slots follow those of the stores added before it, so a frame's
 * slot is one number and only this file knows which store holds it. A dirty frame goes to the store of the highest
 * priority with a free slot; stores of equal priority take turns. Each
 * store writes like a log from its own head. A store leaves gracefully
 * (its frames come back and go elsewhere) or is lost (the tasks with
 * frames or state on it end).
 */

#include "os_kernel.h"

#include <stdlib.h>
#include <string.h>

/* Reads and writes in the background at once; one more is made at once instead. */
#ifndef OS_PAGE_MAX_READS
#define OS_PAGE_MAX_READS 8U
#endif
#ifndef OS_PAGE_MAX_WRITES
#define OS_PAGE_MAX_WRITES 4U
#endif
/* Stores at once. */
#ifndef OS_PAGE_MAX_STORES
#define OS_PAGE_MAX_STORES 4U
#endif
#define OS_PAGE_NO_SLOT 0xFFFFFFFFUL

/*
 * Flags the store's side may read or set from another thread or core: a
 * read or write ends with its status written first and done set after it
 * (release), and the kernel takes done before the status (acquire).
 */
#if defined(__STDC_NO_ATOMICS__)
typedef volatile uint8_t OsPageFlag;
#define OS_PAGE_FLAG_GET(flag) (flag)
#define OS_PAGE_FLAG_PUT(flag, value) ((flag) = (uint8_t)(value))
#else
#include <stdatomic.h>
typedef atomic_uchar OsPageFlag;
#define OS_PAGE_FLAG_GET(flag) atomic_load_explicit(&(flag), memory_order_acquire)
#define OS_PAGE_FLAG_PUT(flag, value) atomic_store_explicit(&(flag), (unsigned char)(value), memory_order_release)
#endif

/* A frame the store reads (for a waiting program) or writes (on its way out) in the background. */
typedef struct OsPageRead
{
    WmMemory* memory;
    uint32_t index;
    uint32_t slot;
    uint32_t task_id;
    OsPageFlag busy;
    uint8_t writing;
    /* Set by os_page_read_done or os_page_write_done, from anywhere, after status. */
    OsPageFlag done;
    int status;
} OsPageRead;

/* Frames a run's slots are kept for together: 4 bytes a frame and a table entry for 64. */
#define OS_PAGE_COPY_RUN 64U

/* The slots of a run, or, while it is spare, the next spare one. */
typedef union OsPageRun
{
    union OsPageRun* next;
    uint32_t slots[OS_PAGE_COPY_RUN]; /* OS_PAGE_NO_SLOT where a frame has none */
} OsPageRun;

/*
 * The slots of a run of OS_PAGE_COPY_RUN frames of a memory, from frame
 * run * OS_PAGE_COPY_RUN, taken when the first of them is stored: an entry
 * of a table of the runs stored (open addressing, Fibonacci hash, linear
 * probing, entries moved back on delete, at most 3/4 full). Runs and the
 * table's room are made when frames are reserved, never when a frame
 * leaves RAM: taking a frame out needs no heap.
 */
typedef struct OsPageCopy
{
    WmMemory* memory; /* NULL: a free entry */
    uint32_t run;
    OsPageRun* slots;
} OsPageCopy;

/* A store: the host's description, and its slots, first among all the stores' slots. */
typedef struct OsPageStoreEntry
{
    /* The host's pointer, by which it names the store. */
    const OsPageStore* key;
    uint32_t priority;
    uint32_t first;
    /* A bit per slot: in use. */
    uint32_t* used;
    uint32_t used_count;
    /* Where the next frame written goes, or the first free slot after it. */
    uint32_t head;
    uint32_t stores;
    uint32_t loads;
    uint8_t present;
    /* Being removed: no frame goes to it. */
    uint8_t leaving;
    uint8_t owns_descriptor;
} OsPageStoreEntry;

typedef struct OsPageState
{
    OsPageStoreEntry entries[OS_PAGE_MAX_STORES];
    /* The first slot a store added next gets. */
    uint32_t next_first;
    /* Among stores of equal priority, the one to try first. */
    uint32_t turn;
    /* The RAM budget and region, from the store set first. */
    uint32_t ram_frames;
    /* That store writes in the background: the pool has room for frames on their way out. */
    uint8_t pool_for_writes;
    uint8_t on;
    uint32_t reserved;
    uint32_t stored;
    uint32_t stores;
    uint32_t loads;
    OsPageRead reads[OS_PAGE_MAX_READS + OS_PAGE_MAX_WRITES];
    /* Writes in the background now. */
    uint32_t writes;
    /* A slot whose background read failed: the next read of it is made at once. */
    uint32_t failed_slot;
    /* The runs of frames stored and their slots: 2^copy_log2 entries (none while copies is NULL), copy_count in use. */
    OsPageCopy* copies;
    uint32_t copy_log2;
    uint32_t copy_count;
    /* Runs made, in use and spare (a list): as many as the frames reserved may need. */
    uint32_t runs;
    OsPageRun* spare;
    WmFramePool frame_pool;
    WmPager pager;
    /* The pool's backing region when it was allocated by the kernel. */
    void* pool;
} OsPageState;

static OsPageState g_page;

/* Not exhaustion (EIO): dropping the code cache and trying again would not bring the frame back. */

/* The store a slot is on, and the slot within it; NULL when no store present has it. */
/* Whether the store's slots have method (an optional one may be NULL). */
static inline int os_page_io_has(const OsPageStore* store, uint32_t method)
{
    return store->io->calls[method] != NULL;
}

/* A method of the store's slots: slot, and frame (wm_frame_size() bytes) for those that take one. */
static int os_page_io_call(const OsPageStore* store, uint32_t method, uint32_t slot, const void* frame)
{
    uint32_t args[WM_POINTER_CELLS + 2U];
    args[0] = slot;
    wm_args_set_pointer(args + 1, frame);
    args[WM_POINTER_CELLS + 1U] = wm_frame_size();
    return (int)wm_object_call(store->io, method, args);
}

static OsPageStoreEntry* os_page_entry_of(uint32_t slot, uint32_t* out_local)
{
    uint32_t i = 0U;

    for (i = 0U; i < OS_PAGE_MAX_STORES; ++i)
    {
        OsPageStoreEntry* entry = &g_page.entries[i];
        if (entry->present && slot - entry->first < entry->key->slots)
        {
            *out_local = slot - entry->first;
            return entry;
        }
    }
    return NULL;
}

static OsPageStoreEntry* os_page_entry_named(const OsPageStore* store)
{
    uint32_t i = 0U;

    for (i = 0U; i < OS_PAGE_MAX_STORES && store != NULL; ++i)
    {
        if (g_page.entries[i].present && g_page.entries[i].key == store)
        {
            return &g_page.entries[i];
        }
    }
    return NULL;
}

/* ---- Frames stored: which slot holds a frame's copy ---- */

#define OS_PAGE_COPIES_MIN_LOG2 4U

static uint32_t os_page_copy_home(const WmMemory* memory, uint32_t run, uint32_t log2)
{
    uint32_t key = (uint32_t)((uintptr_t)memory >> 3) ^ (run * 0x85EBCA6BUL);
    return (uint32_t)(key * 2654435769UL) >> (32U - log2);
}

static OsPageCopy* os_page_copy_find(const WmMemory* memory, uint32_t run)
{
    uint32_t mask = 0U;
    uint32_t at = 0U;

    if (g_page.copies == NULL)
    {
        return NULL;
    }
    mask = (1UL << g_page.copy_log2) - 1U;
    for (at = os_page_copy_home(memory, run, g_page.copy_log2); g_page.copies[at].memory != NULL; at = (at + 1U) & mask)
    {
        if (g_page.copies[at].memory == memory && g_page.copies[at].run == run)
        {
            return &g_page.copies[at];
        }
    }
    return NULL;
}

/* The slot frame index of memory has its copy in, or OS_PAGE_NO_SLOT: none. */
uint32_t os_page_frame_slot(const WmMemory* memory, uint32_t index)
{
    const OsPageCopy* copy = os_page_copy_find(memory, index / OS_PAGE_COPY_RUN);
    return copy != NULL ? copy->slots->slots[index % OS_PAGE_COPY_RUN] : OS_PAGE_NO_SLOT;
}

/* An entry into a free place of the table (it has room). */
static void os_page_copy_put(const OsPageCopy* copy)
{
    uint32_t mask = (1UL << g_page.copy_log2) - 1U;
    uint32_t at = os_page_copy_home(copy->memory, copy->run, g_page.copy_log2);

    while (g_page.copies[at].memory != NULL)
    {
        at = (at + 1U) & mask;
    }
    g_page.copies[at] = *copy;
}

/* The table made anew with 2^log2 entries, those it had put back: 0 when the heap has no room (it stays). */
static int os_page_copies_resize(uint32_t log2)
{
    OsPageCopy* old = g_page.copies;
    uint32_t old_size = old != NULL ? 1UL << g_page.copy_log2 : 0U;
    OsPageCopy* table = (OsPageCopy*)calloc((size_t)1U << log2, sizeof(OsPageCopy));
    uint32_t i = 0U;

    if (table == NULL)
    {
        return 0;
    }
    g_page.copies = table;
    g_page.copy_log2 = log2;
    for (i = 0U; i < old_size; ++i)
    {
        if (old[i].memory != NULL)
        {
            os_page_copy_put(&old[i]);
        }
    }
    free(old);
    return 1;
}

/*
 * Runs and table room for the frames reserved: n frames of a memory in a
 * row (those after a former block's) touch at most n / OS_PAGE_COPY_RUN + 2
 * runs, so the frames reserved and the memories with a pager (one more,
 * for one being made) bound them. Made
 * when more are reserved (0: no heap for them), spare ones freed when
 * fewer are.
 */
static int os_page_runs_fit(void)
{
    uint32_t need = g_page.reserved / OS_PAGE_COPY_RUN + 2U;
    uint32_t log2 = OS_PAGE_COPIES_MIN_LOG2;
    WmMemory* memory = NULL;

    for (memory = wm_memory_next(NULL); memory != NULL; memory = wm_memory_next(memory))
    {
        need += 2U;
    }
    while (need * 4U > 3UL << log2)
    {
        ++log2;
    }
    /* The table: larger now, or smaller when it is twice what is needed and its entries fit. */
    if ((g_page.copies == NULL || log2 > g_page.copy_log2 ||
         (log2 < g_page.copy_log2 && g_page.copy_count * 4U <= 3UL << log2)) &&
        !os_page_copies_resize(log2) && (g_page.copies == NULL || log2 > g_page.copy_log2))
    {
        return 0;
    }
    while (g_page.runs < need)
    {
        OsPageRun* run = (OsPageRun*)malloc(sizeof(OsPageRun));
        if (run == NULL)
        {
            return 0;
        }
        run->next = g_page.spare;
        g_page.spare = run;
        ++g_page.runs;
    }
    while (g_page.runs > need && g_page.spare != NULL)
    {
        OsPageRun* run = g_page.spare;
        g_page.spare = run->next;
        free(run);
        --g_page.runs;
    }
    return 1;
}

/*
 * Where the slot of frame index of memory is kept, its run taken from the
 * spare ones (every slot none) when make and it has none. NULL: no run.
 */
static uint32_t* os_page_copy_cell(WmMemory* memory, uint32_t index, int make)
{
    OsPageCopy* copy = os_page_copy_find(memory, index / OS_PAGE_COPY_RUN);
    OsPageCopy entry;
    uint32_t i = 0U;

    if (copy != NULL || !make)
    {
        return copy != NULL ? &copy->slots->slots[index % OS_PAGE_COPY_RUN] : NULL;
    }
    /* Reserved frames always have one; this holds only if a host stores more than it reserved. */
    if (g_page.spare == NULL || (g_page.copy_count + 1U) * 4U > 3UL << g_page.copy_log2)
    {
        return NULL;
    }
    entry.slots = g_page.spare;
    g_page.spare = entry.slots->next;
    for (i = 0U; i < OS_PAGE_COPY_RUN; ++i)
    {
        entry.slots->slots[i] = OS_PAGE_NO_SLOT;
    }
    entry.memory = memory;
    entry.run = index / OS_PAGE_COPY_RUN;
    os_page_copy_put(&entry);
    ++g_page.copy_count;
    return &entry.slots->slots[index % OS_PAGE_COPY_RUN];
}

/* The run of frame index of memory goes back to the spare ones when none of its frames has a slot. */
static void os_page_copy_tidy(const WmMemory* memory, uint32_t index)
{
    OsPageCopy* copy = os_page_copy_find(memory, index / OS_PAGE_COPY_RUN);
    uint32_t mask = 0U;
    uint32_t hole = 0U;
    uint32_t at = 0U;

    for (at = 0U; copy != NULL && at < OS_PAGE_COPY_RUN; ++at)
    {
        if (copy->slots->slots[at] != OS_PAGE_NO_SLOT)
        {
            return;
        }
    }
    if (copy == NULL)
    {
        return;
    }
    copy->slots->next = g_page.spare;
    g_page.spare = copy->slots;
    mask = (1UL << g_page.copy_log2) - 1U;
    hole = (uint32_t)(copy - g_page.copies);
    /* The entries after it move back where their probe passed the hole. */
    for (at = (hole + 1U) & mask; g_page.copies[at].memory != NULL; at = (at + 1U) & mask)
    {
        uint32_t home = os_page_copy_home(g_page.copies[at].memory, g_page.copies[at].run, g_page.copy_log2);
        if (((at - home) & mask) >= ((at - hole) & mask))
        {
            g_page.copies[hole] = g_page.copies[at];
            hole = at;
        }
    }
    g_page.copies[hole].memory = NULL;
    g_page.copies[hole].slots = NULL;
    --g_page.copy_count;
}

/* Every frame may come to need a slot of its own: the slots of the stores that take frames. */
static uint32_t os_page_limit(void)
{
    uint32_t i = 0U;
    uint32_t slots = 0U;

    for (i = 0U; i < OS_PAGE_MAX_STORES; ++i)
    {
        if (g_page.entries[i].present && !g_page.entries[i].leaving)
        {
            slots += g_page.entries[i].key->slots;
        }
    }
    return slots;
}

static int os_page_reserve(void* context, int32_t frames)
{
    (void)context;
    if (frames > 0 && (uint64_t)g_page.reserved + (uint32_t)frames > os_page_limit())
    {
        return 0;
    }
    g_page.reserved += (uint32_t)frames;
    /* The table's room for them now: a frame leaving RAM later needs no heap. */
    if (!os_page_runs_fit() && frames > 0)
    {
        g_page.reserved -= (uint32_t)frames;
        (void)os_page_runs_fit();
        return 0;
    }
    return 1;
}

/*
 * Take one frame out of RAM that was not touched since the hand last
 * passed it (CLOCK, over the frames in RAM only), going at most rounds
 * times round: 0 when none may go. One round finds only a frame that was
 * cold already; two clear every mark, so a third finds one if any may go.
 */
static int os_page_take_one(uint32_t rounds)
{
    WmMemory* memory = NULL;
    uint32_t index = 0U;
    uint32_t step = 0U;
    uint32_t steps = rounds * wm_pager_resident();

    for (step = 0U; step < steps && wm_pager_hand(&memory, &index); ++step)
    {
        if (wm_memory_frame_look(memory, index) == 0)
        {
            int result = wm_memory_frame_take(memory, index);
            if (result == 0 || result == WM_STOP_PAGE)
            {
                return 1;
            }
        }
    }
    return 0;
}

/*
 * A memory may stay in one block, reached at full speed, while the RAM
 * budget has room for all of its frames. When RAM is short later, a block
 * leaves RAM whole (os_page_block_out_one) and its memory goes on paged.
 */
static int os_page_block(void* context, uint32_t frames)
{
    (void)context;
    return g_page.ram_frames == 0U ||
           (uint64_t)wm_pager_resident() - g_page.writes + frames <= g_page.ram_frames;
}

void os_page_block_in(WmMemory* memory)
{
    uint32_t frames = 0U;
    uint32_t stored = 0U;
    if (memory == NULL || !g_page.on || wm_memory_block_frames(memory) != 0U ||
        (frames = wm_memory_frames(memory)) == 0U)
    {
        return;
    }
    /* Room for all of it besides the frames of it that are in RAM already. */
    if (g_page.ram_frames != 0U &&
        (uint64_t)wm_pager_resident() - wm_memory_resident(memory) / wm_frame_size() + frames > g_page.ram_frames)
    {
        return;
    }
    stored = wm_memory_stored(memory) / wm_frame_size();
    if (stored * 4U > frames)
    {
        return;
    }
    (void)wm_memory_block_in(memory);
}

static int os_page_finish_a_write(void);

/*
 * Room for one frame, the coldest memory first: the block of a task that
 * waits and will not wake soon, whole (a block keeps no marks of its own
 * touches, but the kernel knows when the task wakes); then a frame by
 * CLOCK; then the block of any task between two slices.
 */
static int os_page_make_room(void)
{
    return os_task_block_out_one(1) || os_page_take_one(3U) || os_task_block_out_one(0);
}

static int os_page_room(void* context, int again)
{
    (void)context;
    if (again)
    {
        /* No heap for a frame: a write ends and its frame's RAM goes, or one more frame leaves now. */
        if (os_page_finish_a_write())
        {
            return 1;
        }
        return os_page_make_room() && (g_page.writes == 0U || os_page_finish_a_write());
    }
    /* Pinned frames may keep RAM over its budget for a while; frames being written are on their way out. */
    while (g_page.ram_frames != 0U && wm_pager_resident() - g_page.writes >= g_page.ram_frames)
    {
        if (g_page.writes == OS_PAGE_MAX_WRITES)
        {
            (void)os_page_finish_a_write();
        }
        else if (!os_page_make_room())
        {
            break;
        }
    }
    return 1;
}

static int os_page_local_used(const OsPageStoreEntry* entry, uint32_t local)
{
    return (entry->used[local / 32U] & (1UL << (local % 32U))) != 0U;
}

static void os_page_use_slot(uint32_t slot)
{
    uint32_t local = 0U;
    OsPageStoreEntry* entry = os_page_entry_of(slot, &local);

    if (entry != NULL)
    {
        entry->used[local / 32U] |= 1UL << (local % 32U);
        ++entry->used_count;
        ++g_page.stored;
    }
}

/* A slot of a store that is gone is forgotten already. */
/* A slot freed before, without telling its store: now it may forget what it held. */
static void os_page_tell_dropped(uint32_t slot)
{
    uint32_t local = 0U;
    OsPageStoreEntry* entry = os_page_entry_of(slot, &local);
    if (entry != NULL && !os_page_local_used(entry, local) && os_page_io_has(entry->key, OS_PAGE_DROP))
    {
        (void)os_page_io_call(entry->key, OS_PAGE_DROP, local, NULL);
    }
}

/* The slot is free; tell: and its store may forget what it held (drop), as it is not taken back. */
static void os_page_release_slot(uint32_t slot, int tell)
{
    uint32_t local = 0U;
    OsPageStoreEntry* entry = os_page_entry_of(slot, &local);

    if (entry != NULL && os_page_local_used(entry, local))
    {
        entry->used[local / 32U] &= ~(1UL << (local % 32U));
        --entry->used_count;
        --g_page.stored;
        if (tell && os_page_io_has(entry->key, OS_PAGE_DROP))
        {
            (void)os_page_io_call(entry->key, OS_PAGE_DROP, local, NULL);
        }
    }
}

static void os_page_free_slot(uint32_t slot)
{
    os_page_release_slot(slot, 1);
}

/*
 * The store the next frame goes to: the highest priority with a free slot,
 * equal ones in turn, leaving out the stores in skip (a bit each), which
 * said this frame does not fit.
 */
static OsPageStoreEntry* os_page_entry_for_write(uint32_t skip)
{
    OsPageStoreEntry* best = NULL;
    uint32_t best_at = 0U;
    uint32_t n = 0U;

    for (n = 0U; n < OS_PAGE_MAX_STORES; ++n)
    {
        uint32_t i = (g_page.turn + n) % OS_PAGE_MAX_STORES;
        OsPageStoreEntry* entry = &g_page.entries[i];
        if (entry->present && !entry->leaving && entry->used_count < entry->key->slots && !(skip & (1U << i)) &&
            (best == NULL || entry->priority > best->priority))
        {
            best = entry;
            best_at = i;
        }
    }
    if (best != NULL)
    {
        g_page.turn = (best_at + 1U) % OS_PAGE_MAX_STORES;
    }
    return best;
}

/*
 * A slot for a dirty frame: in the store it should go to, the next free one
 * after the last written there, and the slot it had is free from then on.
 * Undone with os_page_slot_back when the write fails.
 */
static uint32_t os_page_next_slot(uint32_t old, uint32_t skip)
{
    OsPageStoreEntry* entry = NULL;
    uint32_t index = 0U;

    /* Free for the choice, kept by its store until the new write is done (os_page_place tells it then). */
    if (old != OS_PAGE_NO_SLOT)
    {
        os_page_release_slot(old, 0);
    }
    entry = os_page_entry_for_write(skip);
    if (entry == NULL)
    {
        if (old != OS_PAGE_NO_SLOT)
        {
            os_page_use_slot(old);
        }
        return OS_PAGE_NO_SLOT;
    }
    index = entry->head;
    while (os_page_local_used(entry, index))
    {
        index = index + 1U == entry->key->slots ? 0U : index + 1U;
    }
    entry->head = index + 1U == entry->key->slots ? 0U : index + 1U;
    os_page_use_slot(entry->first + index);
    return entry->first + index;
}

static void os_page_slot_back(uint32_t old, uint32_t index)
{
    os_page_release_slot(index, 0);
    if (old != OS_PAGE_NO_SLOT)
    {
        os_page_use_slot(old);
    }
}

/* Write or read a frame at once, in the store its slot is on. */
static int os_page_store_write(uint32_t slot, const void* frame)
{
    uint32_t local = 0U;
    OsPageStoreEntry* entry = os_page_entry_of(slot, &local);
    int status = entry != NULL ? os_page_io_call(entry->key, OS_PAGE_WRITE, local, frame) : -WM_EIO;

    if (status == 0)
    {
        ++entry->stores;
        ++g_page.stores;
    }
    return status;
}

static int os_page_store_read(uint32_t slot, void* frame)
{
    uint32_t local = 0U;
    OsPageStoreEntry* entry = os_page_entry_of(slot, &local);
    int status = entry != NULL ? os_page_io_call(entry->key, OS_PAGE_READ, local, frame) : -WM_EIO;

    if (status == 0)
    {
        ++entry->loads;
        ++g_page.loads;
    }
    return status;
}

/* Why a frame could not be read: its store is gone, or it failed. */
static int os_page_read_error(uint32_t slot)
{
    uint32_t local = 0U;
    return os_page_entry_of(slot, &local) == NULL ? OS_FAIL(PAGE_STORE_GONE) : OS_FAIL(PAGE_READ_FAILED);
}

/*
 * Write frame to a new slot, the one it had (old) freed: in the store it
 * should go to, or the next one when it does not fit there (a compressed
 * store full, or a frame that compresses badly). The slot, or
 * OS_PAGE_NO_SLOT with *out_status saying why.
 */
static uint32_t os_page_place(uint32_t old, const void* frame, int* out_status)
{
    uint32_t skip = 0U;
    for (;;)
    {
        uint32_t local = 0U;
        uint32_t index = os_page_next_slot(old, skip);
        OsPageStoreEntry* entry;
        if (index == OS_PAGE_NO_SLOT)
        {
            *out_status = -WM_ELIMIT;
            return OS_PAGE_NO_SLOT;
        }
        entry = os_page_entry_of(index, &local);
        *out_status = os_page_store_write(index, frame);
        if (*out_status == 0)
        {
            /* The copy the frame had is no longer needed: its store may forget it. */
            if (old != OS_PAGE_NO_SLOT && old != index)
            {
                os_page_tell_dropped(old);
            }
            return index;
        }
        os_page_slot_back(old, index);
        if (*out_status != -WM_ETOOLONG || entry == NULL)
        {
            return OS_PAGE_NO_SLOT;
        }
        skip |= 1U << (uint32_t)(entry - g_page.entries);
    }
}

/* Write frame to a new slot in place of *slot (OS_PAGE_NO_SLOT: none), which says the new one then. */
static int os_page_write_slot(uint32_t* slot, const uint8_t* frame)
{
    int status = 0;
    uint32_t index = os_page_place(*slot, frame, &status);
    if (index == OS_PAGE_NO_SLOT)
    {
        return status == -WM_ELIMIT ? OS_FAIL(PAGE_STORE_FULL) : OS_FAIL(PAGE_STORE_FAILED);
    }
    *slot = index;
    return 0;
}

static int os_page_read_slot(uint32_t slot, uint8_t* frame)
{
    return os_page_store_read(slot, frame) == 0 ? 0 : os_page_read_error(slot);
}

/* The pager's calls (vm wm.h, WmPager): the frame's slot found in the table, and noted there when it changes. */
static int os_page_write(void* context, WmMemory* memory, uint32_t index, const uint8_t* frame)
{
    uint32_t* cell = os_page_copy_cell(memory, index, 1);
    int status = 0;
    (void)context;
    if (cell == NULL)
    {
        return OS_FAIL(PAGE_STORE_FAILED);
    }
    status = os_page_write_slot(cell, frame);
    if (status != 0)
    {
        os_page_copy_tidy(memory, index);
    }
    return status;
}

static int os_page_read(void* context, WmMemory* memory, uint32_t index, uint8_t* frame)
{
    (void)context;
    return os_page_read_slot(os_page_frame_slot(memory, index), frame);
}

static void os_page_drop(void* context, WmMemory* memory, uint32_t index)
{
    uint32_t* cell = os_page_copy_cell(memory, index, 0);
    (void)context;
    if (cell != NULL)
    {
        os_page_free_slot(*cell);
        *cell = OS_PAGE_NO_SLOT;
        os_page_copy_tidy(memory, index);
    }
}

static OsPageRead* os_page_read_of(uint32_t slot)
{
    uint32_t i = 0U;

    for (i = 0U; i < OS_PAGE_MAX_READS + OS_PAGE_MAX_WRITES; ++i)
    {
        if (OS_PAGE_FLAG_GET(g_page.reads[i].busy) && g_page.reads[i].slot == slot)
        {
            return &g_page.reads[i];
        }
    }
    return NULL;
}

static int os_page_read_start(void* context, WmMemory* memory, uint32_t index, uint8_t* frame)
{
    OsPageRead* read = NULL;
    int status = 0;
    uint32_t local = 0U;
    uint32_t slot = os_page_frame_slot(memory, index);
    OsPageStoreEntry* entry = os_page_entry_of(slot, &local);
    uint32_t i = 0U;
    (void)context;

    for (i = 0U; i < OS_PAGE_MAX_READS && read == NULL; ++i)
    {
        read = OS_PAGE_FLAG_GET(g_page.reads[i].busy) ? NULL : &g_page.reads[i];
    }
    /* A store that reads at once, no room to note it, or it failed in the background just now: read it at once. */
    if (entry == NULL || !os_page_io_has(entry->key, OS_PAGE_READ_START) || read == NULL || slot == g_page.failed_slot)
    {
        g_page.failed_slot = OS_PAGE_NO_SLOT;
        return os_page_read_slot(slot, frame);
    }
    read->memory = memory;
    read->index = index;
    read->slot = slot;
    read->task_id = os_task_get_id(os_task_get_current());
    OS_PAGE_FLAG_PUT(read->done, 0U);
    read->writing = 0U;
    OS_PAGE_FLAG_PUT(read->busy, 1U);
    status = os_page_io_call(entry->key, OS_PAGE_READ_START, local, frame);
    if (status == -WM_EINPROGRESS)
    {
        return WM_STOP_PAGE;
    }
    OS_PAGE_FLAG_PUT(read->busy, 0U);
    /* The store cannot start another now: read it at once. */
    if (status == -WM_EBUSY)
    {
        return os_page_read_slot(slot, frame);
    }
    if (status != 0)
    {
        return OS_FAIL(PAGE_READ_FAILED);
    }
    ++entry->loads;
    ++g_page.loads;
    return 0;
}

/* The store's finish for a read or write in flight, by its slot among all stores. */
static int os_page_store_finish(uint32_t slot)
{
    uint32_t local = 0U;
    OsPageStoreEntry* entry = os_page_entry_of(slot, &local);
    return entry != NULL && os_page_io_has(entry->key, OS_PAGE_FINISH) ? os_page_io_call(entry->key, OS_PAGE_FINISH, local, NULL)
                                                        : -WM_EIO;
}

/* Someone needs a frame still being read (or written): it ends now, and the program that waits for it may go on. */
static int os_page_finish_slot(uint32_t slot)
{
    OsPageRead* read = os_page_read_of(slot);
    int status = 0;

    if (read == NULL)
    {
        return 0;
    }
    status = OS_PAGE_FLAG_GET(read->done) ? read->status : os_page_store_finish(slot);
    OS_PAGE_FLAG_PUT(read->busy, 0U);
    if (read->writing)
    {
        /* The memory frees or keeps the frame itself. */
        --g_page.writes;
        g_page.stores += status == 0 ? 1U : 0U;
        return status == 0 ? 0 : OS_FAIL(PAGE_STORE_FAILED);
    }
    if (status == 0)
    {
        ++g_page.loads;
    }
    os_page_wait_end(read->task_id);
    return status == 0 ? 0 : os_page_read_error(slot);
}

/* A write in the background ended (status): the frame's RAM goes, or it stays, dirty. */
static void os_page_write_ended(OsPageRead* write, int status)
{
    OS_PAGE_FLAG_PUT(write->busy, 0U);
    --g_page.writes;
    g_page.stores += status == 0 ? 1U : 0U;
    wm_memory_frame_stored(write->memory, write->index, status == 0 ? 0 : OS_FAIL(PAGE_STORE_FAILED));
}

/* Wait for one write in flight to end: 0 when none is. */
static int os_page_finish_a_write(void)
{
    uint32_t i = 0U;

    for (i = 0U; i < OS_PAGE_MAX_READS + OS_PAGE_MAX_WRITES; ++i)
    {
        OsPageRead* write = &g_page.reads[i];
        if (OS_PAGE_FLAG_GET(write->busy) && write->writing)
        {
            os_page_write_ended(write, OS_PAGE_FLAG_GET(write->done) ? write->status : os_page_store_finish(write->slot));
            return 1;
        }
    }
    return 0;
}

static int os_page_finish(void* context, WmMemory* memory, uint32_t index)
{
    (void)context;
    return os_page_finish_slot(os_page_frame_slot(memory, index));
}

/* Start writing frame in the background to a new slot in place of *slot, as os_page_write_slot. */
static int os_page_write_start_slot(uint32_t* slot, const uint8_t* frame, WmMemory* memory, uint32_t index)
{
    OsPageRead* write = NULL;
    OsPageStoreEntry* entry = NULL;
    uint32_t local = 0U;
    uint32_t old = *slot;
    uint32_t chosen = 0U;
    int status = 0;
    uint32_t i = 0U;

    for (i = 0U; i < OS_PAGE_MAX_READS + OS_PAGE_MAX_WRITES && write == NULL; ++i)
    {
        write = OS_PAGE_FLAG_GET(g_page.reads[i].busy) ? NULL : &g_page.reads[i];
    }
    if (write == NULL || g_page.writes == OS_PAGE_MAX_WRITES)
    {
        return os_page_write_slot(slot, frame);
    }
    chosen = os_page_next_slot(old, 0U);
    if (chosen == OS_PAGE_NO_SLOT)
    {
        return OS_FAIL(PAGE_STORE_FULL);
    }
    entry = os_page_entry_of(chosen, &local);
    /* A store that writes at once, or no room in the pool for frames on their way out: written now. */
    if (!os_page_io_has(entry->key, OS_PAGE_WRITE_START) || !g_page.pool_for_writes)
    {
        os_page_slot_back(old, chosen);
        return os_page_write_slot(slot, frame);
    }
    write->memory = memory;
    write->index = index;
    write->slot = chosen;
    write->task_id = 0U;
    OS_PAGE_FLAG_PUT(write->done, 0U);
    write->writing = 1U;
    OS_PAGE_FLAG_PUT(write->busy, 1U);
    status = os_page_io_call(entry->key, OS_PAGE_WRITE_START, local, frame);
    if (status == -WM_EINPROGRESS)
    {
        ++g_page.writes;
        *slot = chosen;
        /* The frame in RAM is the one to keep until the write ends: the copy it had is not needed. */
        if (old != OS_PAGE_NO_SLOT && old != chosen)
        {
            os_page_tell_dropped(old);
        }
        return WM_STOP_PAGE;
    }
    OS_PAGE_FLAG_PUT(write->busy, 0U);
    os_page_slot_back(old, chosen);
    /* The store cannot start another now: write it at once. */
    return status == -WM_EBUSY ? os_page_write_slot(slot, frame) : OS_FAIL(PAGE_STORE_FAILED);
}

static int os_page_write_start(void* context, WmMemory* memory, uint32_t index, const uint8_t* frame)
{
    uint32_t* cell = os_page_copy_cell(memory, index, 1);
    int status = 0;
    (void)context;
    if (cell == NULL)
    {
        return OS_FAIL(PAGE_STORE_FAILED);
    }
    status = os_page_write_start_slot(cell, frame, memory, index);
    if (status != 0 && status != WM_STOP_PAGE)
    {
        os_page_copy_tidy(memory, index);
    }
    return status;
}

void os_page_store_done(const OsPageStore* store, uint32_t slot, int status)
{
    uint32_t i = 0U;

    /* From anywhere: the entries are only read here, and a store that ends is never removed mid-flight. */
    for (i = 0U; i < OS_PAGE_MAX_STORES; ++i)
    {
        if (g_page.entries[i].present && g_page.entries[i].key == store)
        {
            OsPageRead* read = os_page_read_of(g_page.entries[i].first + slot);
            if (read != NULL)
            {
                read->status = status;
                OS_PAGE_FLAG_PUT(read->done, 1U);
            }
            return;
        }
    }
}

/* The store set with os_page_store_set is the first entry. */
void os_page_write_done(uint32_t slot, int status)
{
    os_page_store_done(g_page.entries[0].key, slot, status);
}

void os_page_read_done(uint32_t slot, int status)
{
    os_page_store_done(g_page.entries[0].key, slot, status);
}

void os_page_poll(void)
{
    uint32_t i = 0U;

    for (i = 0U; i < OS_PAGE_MAX_READS + OS_PAGE_MAX_WRITES; ++i)
    {
        OsPageRead* read = &g_page.reads[i];
        if (OS_PAGE_FLAG_GET(read->busy) && OS_PAGE_FLAG_GET(read->done) && read->writing)
        {
            os_page_write_ended(read, read->status);
        }
        else if (OS_PAGE_FLAG_GET(read->busy) && OS_PAGE_FLAG_GET(read->done))
        {
            int status = read->status;
            OS_PAGE_FLAG_PUT(read->busy, 0U);
            if (status == 0)
            {
                ++g_page.loads;
            }
            else
            {
                g_page.failed_slot = read->slot;
            }
            wm_memory_frame_loaded(read->memory, read->index, status == 0 ? 0 : os_page_read_error(read->slot));
            os_page_wait_end(read->task_id);
        }
    }
}

static const OsPageHooks g_page_hooks = {
    os_page_poll, os_page_clean_one, os_page_block_in, os_task_swap_in, os_task_swap_out_one, os_page_image_load,
    os_swap_discard, os_page_shutdown,
};

/* Base pager descriptor. Each paging session enables its own background callbacks. */
static const WmPager page_pager = {&wm_pager, NULL, os_page_reserve, os_page_room, os_page_write, os_page_read, os_page_drop, NULL, NULL, NULL, os_page_block};

uint32_t os_page_ram_bytes(const OsPageStore* store)
{
    if (store == NULL || store->ram_frames == 0U)
    {
        return 0U;
    }
    return (store->ram_frames + (os_page_io_has(store, OS_PAGE_WRITE_START) ? OS_PAGE_MAX_WRITES : 0U)) * wm_frame_size();
}

/* Background reads and writes when some store has them. */
static void os_page_set_background(void)
{
    uint32_t i = 0U;
    uint8_t reads = 0U;
    uint8_t writes = 0U;

    for (i = 0U; i < OS_PAGE_MAX_STORES; ++i)
    {
        const OsPageStoreEntry* entry = &g_page.entries[i];
        reads |= (uint8_t)(entry->present && os_page_io_has(entry->key, OS_PAGE_READ_START));
        writes |= (uint8_t)(entry->present && os_page_io_has(entry->key, OS_PAGE_WRITE_START));
    }
    g_page.pager.read_start = reads ? os_page_read_start : NULL;
    g_page.pager.write_start = writes ? os_page_write_start : NULL;
    g_page.pager.finish = reads || writes ? os_page_finish : NULL;
}

static int os_page_check(const OsPageStore* store)
{
    if (store == NULL || store->io == NULL || !os_page_io_has(store, OS_PAGE_WRITE) || !os_page_io_has(store, OS_PAGE_READ) ||
        store->slots == 0U ||
        ((os_page_io_has(store, OS_PAGE_READ_START) || os_page_io_has(store, OS_PAGE_WRITE_START)) &&
         !os_page_io_has(store, OS_PAGE_FINISH)))
    {
        return -WM_EINVAL;
    }
    return 0;
}

/* A store in a free entry, its slots after all the others'. */
static int os_page_entry_add(const OsPageStore* store, uint32_t priority, uint8_t owns_descriptor)
{
    uint32_t i = 0U;
    uint32_t* used = NULL;

    for (i = 0U; i < OS_PAGE_MAX_STORES && g_page.entries[i].present; ++i)
    {
    }
    if (i == OS_PAGE_MAX_STORES || (uint64_t)g_page.next_first + store->slots > OS_PAGE_NO_SLOT)
    {
        return -WM_ELIMIT;
    }
    used = (uint32_t*)calloc((store->slots + 31U) / 32U, sizeof(uint32_t));
    if (used == NULL)
    {
        return -WM_ENOMEM;
    }
    memset(&g_page.entries[i], 0, sizeof(g_page.entries[i]));
    g_page.entries[i].key = store;
    g_page.entries[i].priority = priority;
    g_page.entries[i].first = g_page.next_first;
    g_page.entries[i].used = used;
    g_page.entries[i].present = 1U;
    g_page.entries[i].owns_descriptor = owns_descriptor;
    g_page.next_first += store->slots;
    os_page_set_background();
    return 0;
}

static void os_page_entry_forget(OsPageStoreEntry* entry)
{
    g_page.stored -= entry->used_count;
    free(entry->used);
    if (entry->owns_descriptor)
    {
        free((void*)entry->key);
    }
    memset(entry, 0, sizeof(*entry));
    os_page_set_background();
}

int os_page_store_set(const OsPageStore* store)
{
    int status = 0;

    if (os_get_task_count() != 0U)
    {
        return -WM_EBUSY;
    }
    if (store != NULL && os_page_check(store) != 0)
    {
        return -WM_EINVAL;
    }
    os_page_shutdown();
    if (store == NULL)
    {
        return 0;
    }
    g_page.pager = page_pager;
    /* The frames in RAM, one region set aside now: they never cut up the heap (vm decision 6). */
    if (store->ram_frames != 0U && store->ram == NULL)
    {
        g_page.pool = malloc(os_page_ram_bytes(store));
        if (g_page.pool == NULL)
        {
            return -WM_ENOMEM;
        }
    }
    status = os_page_entry_add(store, 0U, 0U);
    if (status != 0)
    {
        free(g_page.pool);
        g_page.pool = NULL;
        return status;
    }
    /* The engine's pager and frame pool, as parts it detaches at shutdown (wm.h). */
    if (store->ram_frames != 0U)
    {
        g_page.frame_pool.part = &wm_frame_pool;
        g_page.frame_pool.memory = store->ram != NULL ? (uint8_t*)store->ram : (uint8_t*)g_page.pool;
        g_page.frame_pool.frames = os_page_ram_bytes(store) / wm_frame_size();
        if (wm_part_attach(&g_page.frame_pool.part) != 0)
        {
            os_page_shutdown();
            return -WM_ENOMEM;
        }
    }
    if (wm_part_attach(&g_page.pager.part) != 0)
    {
        (void)wm_part_detach(&g_page.frame_pool.part);
        os_page_shutdown();
        return -WM_ENOMEM;
    }
    g_page.ram_frames = store->ram_frames;
    g_page.pool_for_writes = (uint8_t)(store->ram_frames == 0U || os_page_io_has(store, OS_PAGE_WRITE_START));
    g_page.on = 1U;
    g_page.failed_slot = OS_PAGE_NO_SLOT;
    g_os.page = &g_page_hooks;
    return 0;
}

static int os_page_add(const OsPageStore* store, uint32_t priority, uint8_t owns_descriptor)
{
    if (!g_page.on)
    {
        return -WM_EUNSUPPORTED;
    }
    if (os_page_check(store) != 0 || store->ram_frames != 0U || store->ram != NULL)
    {
        return -WM_EINVAL;
    }
    if (os_page_entry_named(store) != NULL)
    {
        return -WM_EBUSY;
    }
    return os_page_entry_add(store, priority, owns_descriptor);
}

int os_page_store_add(const OsPageStore* store, uint32_t priority) { return os_page_add(store, priority, 0U); }

int os_page_store_add_owned(OsOwnedPageStore* store, uint32_t priority)
{
    return os_page_add(&store->store, priority, 1U);
}

const OsPageStore* os_page_store_for_io(const WmObject* io)
{
    for (uint32_t i = 0U; i < OS_PAGE_MAX_STORES; ++i)
    {
        if (g_page.entries[i].present && g_page.entries[i].key->io == io)
        {
            return g_page.entries[i].key;
        }
    }
    return NULL;
}

const OsPageStore* os_page_store_for_part(const WmPart* owner)
{
    for (uint32_t i = 0U; i < OS_PAGE_MAX_STORES; ++i)
    {
        const OsPageStoreEntry* entry = &g_page.entries[i];
        if (entry->present && entry->owns_descriptor && ((const OsOwnedPageStore*)entry->key)->owner == owner)
        {
            return entry->key;
        }
    }
    return NULL;
}

int os_page_store_priority(const OsPageStore* store, uint32_t priority)
{
    OsPageStoreEntry* entry = os_page_entry_named(store);

    if (entry == NULL)
    {
        return -WM_EINVAL;
    }
    entry->priority = priority;
    return 0;
}

/* Every read and write in the background ends now. */
static void os_page_finish_all(void)
{
    uint32_t i = 0U;

    while (os_page_finish_a_write())
    {
    }
    for (i = 0U; i < OS_PAGE_MAX_READS + OS_PAGE_MAX_WRITES; ++i)
    {
        if (OS_PAGE_FLAG_GET(g_page.reads[i].busy))
        {
            (void)os_page_finish_slot(g_page.reads[i].slot);
        }
    }
}

/* A swapped-out task's state, its slots on the store that leaves copied to others. */
static int os_page_image_move(OsPageImage* image, void* context)
{
    const OsPageStoreEntry* leaving = (const OsPageStoreEntry*)context;
    uint8_t* buffer = NULL;
    uint32_t i = 0U;
    int status = 0;

    for (i = 0U; i < image->count && status == 0; ++i)
    {
        uint32_t old = image->slots[i];
        uint32_t slot = 0U;
        if (old - leaving->first >= leaving->key->slots)
        {
            continue;
        }
        /* A frame as the programs' are (vm wm_frame_get): the pager makes room for it when the heap is short. */
        if (buffer == NULL && (buffer = wm_frame_get()) == NULL)
        {
            return -WM_ENOMEM;
        }
        status = os_page_store_read(old, buffer);
        if (status != 0)
        {
            break;
        }
        slot = os_page_place(old, buffer, &status);
        if (slot == OS_PAGE_NO_SLOT)
        {
            break;
        }
        image->slots[i] = slot;
    }
    wm_frame_put(buffer);
    return status;
}

int os_page_store_remove(const OsPageStore* store)
{
    OsPageStoreEntry* entry = os_page_entry_named(store);
    WmMemory* memory = NULL;
    int status = 0;

    if (entry == NULL)
    {
        return -WM_EINVAL;
    }
    /* The other stores must hold every frame promised. */
    entry->leaving = 1U;
    if (g_page.reserved > os_page_limit())
    {
        entry->leaving = 0U;
        return -WM_EBUSY;
    }
    os_page_finish_all();
    /* Each frame on it comes into RAM, dirty and without a slot: it goes to another store when it leaves. */
    for (memory = wm_memory_next(NULL); memory != NULL && status == 0; memory = wm_memory_next(memory))
    {
        uint32_t index = 0U;
        uint32_t frames = wm_memory_frames(memory);
        for (index = 0U; index < frames && status == 0; ++index)
        {
            if (os_page_frame_slot(memory, index) - entry->first < entry->key->slots &&
                wm_memory_frame_unstore(memory, index) != 0)
            {
                status = -WM_EIO;
            }
        }
    }
    if (status == 0)
    {
        status = os_swap_images_each(os_page_image_move, entry);
    }
    if (status != 0 || entry->used_count != 0U)
    {
        /* What moved stays moved; the store stays, and takes frames again. */
        entry->leaving = 0U;
        return status != 0 ? status : -WM_EIO;
    }
    os_page_entry_forget(entry);
    return 0;
}

int os_page_store_lost(const OsPageStore* store)
{
    OsPageStoreEntry* entry = os_page_entry_named(store);
    uint32_t first = 0U;
    uint32_t count = 0U;
    uint32_t i = 0U;

    if (entry == NULL)
    {
        return -WM_EINVAL;
    }
    first = entry->first;
    count = entry->key->slots;
    /* Reads and writes on their way to it end as failed: nobody waits for a store that is gone. */
    for (i = 0U; i < OS_PAGE_MAX_READS + OS_PAGE_MAX_WRITES; ++i)
    {
        OsPageRead* read = &g_page.reads[i];
        if (OS_PAGE_FLAG_GET(read->busy) && read->slot - first < count)
        {
            read->status = -WM_EIO;
            OS_PAGE_FLAG_PUT(read->done, 1U);
        }
    }
    os_page_entry_forget(entry);
    os_page_poll();
    /* Every task with a frame or its state on it ends; the others go on. */
    os_tasks_end_on_slots(first, count, OS_REASON_PAGE_STORE_GONE);
    return 0;
}

int os_page_get_store_stats(const OsPageStore* store, OsPageStoreStats* out_stats)
{
    const OsPageStoreEntry* entry = os_page_entry_named(store);

    if (entry == NULL || out_stats == NULL)
    {
        return -WM_EINVAL;
    }
    out_stats->priority = entry->priority;
    out_stats->slots = entry->key->slots;
    out_stats->used_slots = entry->used_count;
    out_stats->stores = entry->stores;
    out_stats->loads = entry->loads;
    return 0;
}

int os_page_store_on(void)
{
    return g_page.on;
}

int os_page_clean_one(void)
{
    /* Only under pressure: with RAM to spare, frames may never need to leave, and writes wear a card. */
    if (!g_page.on || g_page.ram_frames == 0U || (uint64_t)wm_pager_resident() * 4U < (uint64_t)g_page.ram_frames * 3U)
    {
        return 0;
    }
    return os_task_clean_one();
}

/* ---- State images: a snapshot in slots, a frame's size at a time ---- */

/* A slot holds a frame: WM_FRAME_SIZE bytes, as the interpreter is built. */
#define OS_PAGE_SLOT_BYTES wm_frame_size()

typedef struct OsPageImageStream
{
    OsPageImage* image;
    const OsPageImage* source;
    uint8_t* buffer;
    uint32_t used;
    uint32_t next;
    int status;
} OsPageImageStream;

/* The buffer, full or the last part padded, into a slot reserved for it. */
static int os_page_image_flush(OsPageImageStream* stream)
{
    OsPageImage* image = stream->image;
    uint32_t* slots = NULL;
    uint32_t slot = 0U;
    int status = 0;

    if (!os_page_reserve(NULL, 1))
    {
        return -WM_ENOMEM;
    }
    slots = (uint32_t*)realloc(image->slots, ((size_t)image->count + 1U) * sizeof(uint32_t));
    if (slots == NULL)
    {
        os_page_reserve(NULL, -1);
        return -WM_ENOMEM;
    }
    image->slots = slots;
    memset(stream->buffer + stream->used, 0, OS_PAGE_SLOT_BYTES - stream->used);
    slot = os_page_place(OS_PAGE_NO_SLOT, stream->buffer, &status);
    if (slot == OS_PAGE_NO_SLOT)
    {
        os_page_reserve(NULL, -1);
        return status == -WM_ELIMIT ? -WM_ENOMEM : -WM_EIO;
    }
    image->slots[image->count++] = slot;
    stream->used = 0U;
    return 0;
}

static int os_page_image_put(void* context, const void* data, uint32_t size)
{
    OsPageImageStream* stream = (OsPageImageStream*)context;
    const uint8_t* bytes = (const uint8_t*)data;

    while (size > 0U && stream->status == 0)
    {
        uint32_t n = OS_PAGE_SLOT_BYTES - stream->used < size ? OS_PAGE_SLOT_BYTES - stream->used : size;
        memcpy(stream->buffer + stream->used, bytes, n);
        stream->used += n;
        stream->image->bytes += n;
        bytes += n;
        size -= n;
        if (stream->used == OS_PAGE_SLOT_BYTES)
        {
            stream->status = os_page_image_flush(stream);
        }
    }
    return stream->status == 0 ? 0 : OS_FAIL(PAGE_STORE_FAILED);
}

static int os_page_image_get(void* context, void* data, uint32_t size)
{
    OsPageImageStream* stream = (OsPageImageStream*)context;
    uint8_t* bytes = (uint8_t*)data;

    while (size > 0U && stream->status == 0)
    {
        uint32_t n = 0U;
        if (stream->used == OS_PAGE_SLOT_BYTES || stream->next == 0U)
        {
            if (stream->next == stream->source->count)
            {
                stream->status = -WM_EIO;
                break;
            }
            stream->status = os_page_store_read(stream->source->slots[stream->next++], stream->buffer);
            stream->used = 0U;
            continue;
        }
        n = OS_PAGE_SLOT_BYTES - stream->used < size ? OS_PAGE_SLOT_BYTES - stream->used : size;
        memcpy(bytes, stream->buffer + stream->used, n);
        stream->used += n;
        bytes += n;
        size -= n;
    }
    return stream->status == 0 ? 0 : OS_FAIL(PAGE_STORE_FAILED);
}

int os_page_image_save(OsPageImage* image, WmRuntime* runtime, WmInstance* instance, int* out_result)
{
    OsPageImageStream stream;

    memset(image, 0, sizeof(*image));
    memset(&stream, 0, sizeof(stream));
    stream.image = image;
    if (!g_page.on)
    {
        return -WM_EUNSUPPORTED;
    }
    /* A frame as the programs' are (vm wm_frame_get): the pager makes room for it when the heap is short. */
    stream.buffer = wm_frame_get();
    if (stream.buffer == NULL)
    {
        return -WM_ENOMEM;
    }
    *out_result = wm_snapshot_write_state(runtime, instance, os_page_image_put, &stream);
    if (*out_result == 0 && stream.used > 0U)
    {
        stream.status = os_page_image_flush(&stream);
    }
    wm_frame_put(stream.buffer);
    if (*out_result != 0 || stream.status != 0)
    {
        os_page_image_drop(image);
        return stream.status != 0 ? stream.status : -WM_EBADPROGRAM;
    }
    return 0;
}

int os_page_image_load(const OsPageImage* image, WmRuntime* runtime, WmInstance* instance, int* out_result)
{
    OsPageImageStream stream;

    memset(&stream, 0, sizeof(stream));
    stream.source = image;
    stream.buffer = wm_frame_get();
    if (stream.buffer == NULL)
    {
        return -WM_ENOMEM;
    }
    *out_result = wm_snapshot_read(runtime, instance, os_page_image_get, &stream);
    wm_frame_put(stream.buffer);
    if (stream.status != 0)
    {
        return stream.status;
    }
    if (*out_result == 0)
    {
        return 0;
    }
    /* Out of heap for the state: the task can wait for room (decision 19). */
    return *out_result == -WM_ENOMEM ? -WM_ENOMEM : -WM_EBADPROGRAM;
}

void os_page_image_drop(OsPageImage* image)
{
    uint32_t i = 0U;

    for (i = 0U; i < image->count && g_page.on; ++i)
    {
        os_page_free_slot(image->slots[i]);
    }
    if (image->count > 0U && g_page.on)
    {
        os_page_reserve(NULL, -(int32_t)image->count);
    }
    free(image->slots);
    memset(image, 0, sizeof(*image));
}

int os_page_get_stats(OsPageStats* out_stats)
{
    if (out_stats == NULL)
    {
        return -WM_EINVAL;
    }
    memset(out_stats, 0, sizeof(*out_stats));
    if (!g_page.on)
    {
        return 0;
    }
    out_stats->reserved_frames = g_page.reserved;
    out_stats->limit_frames = os_page_limit();
    out_stats->ram_frames = wm_pager_resident();
    out_stats->stored_frames = g_page.stored;
    out_stats->stores = g_page.stores;
    out_stats->loads = g_page.loads;
    return 0;
}

void os_page_shutdown(void)
{
    uint32_t i = 0U;

    if (g_page.on)
    {
        (void)wm_part_detach(&g_page.pager.part);
        (void)wm_part_detach(&g_page.frame_pool.part);
    }
    for (i = 0U; i < OS_PAGE_MAX_STORES; ++i)
    {
        free(g_page.entries[i].used);
        if (g_page.entries[i].owns_descriptor)
        {
            free((void*)g_page.entries[i].key);
        }
    }
    free(g_page.pool);
    for (i = 0U; g_page.copies != NULL && i < 1UL << g_page.copy_log2; ++i)
    {
        free(g_page.copies[i].slots);
    }
    while (g_page.spare != NULL)
    {
        OsPageRun* run = g_page.spare;
        g_page.spare = run->next;
        free(run);
    }
    free(g_page.copies);
    memset(&g_page, 0, sizeof(g_page));
    g_os.page = NULL;
}

/* ---- As parts (wm.h, WmPart) ------------------------------------------------------------------------------- */

/* The first store listed turns paging on and gives the RAM budget; those after it add slots. */
static int os_page_store_attach(WmEngine* engine, const WmPart* part)
{
    (void)engine;
    const OsPageStore* store = (const OsPageStore*)part;
    int status = 0;

    if (g_page.on)
    {
        return os_part_result(os_page_store_add(store, store->priority));
    }
    status = os_page_store_set(store);
    if (status == 0 && store->priority != 0U)
    {
        status = os_page_store_priority(store, store->priority);
    }
    return os_part_result(status);
}

static int os_page_store_detach(WmEngine* engine, const WmPart* part)
{
    (void)engine;
    const OsPageStoreEntry* entry = os_page_entry_named((const OsPageStore*)part);
    if (entry == NULL)
    {
        return 0;
    }
    if (entry->first != 0U)
    {
        return os_part_result(os_page_store_remove(entry->key));
    }
    /* The first store supplies the whole paging session and its RAM budget. */
    if (os_get_task_count() != 0U || wm_memory_next(NULL) != NULL || wm_pager_resident() != 0U)
    {
        return os_part_result(-WM_EBUSY);
    }
    for (uint32_t i = 0U; i < OS_PAGE_MAX_STORES; ++i)
    {
        if (g_page.entries[i].present && &g_page.entries[i] != entry)
        {
            return os_part_result(-WM_EBUSY);
        }
    }
    os_page_shutdown();
    return 0;
}

const WmPartKind os_page_store = {.name = "page store", .attach = os_page_store_attach, .detach = os_page_store_detach,
                                  .default_engine = 1};

/* The slots of a page store: an object, never attached itself (its store is). */
static const WmMethod os_page_io_methods[] = {{"write", "i(ib)"}, {"read", "i(iB)"},  {"read_start", "i(ih)"},
                                              {"finish", "i(i)"}, {"write_start", "i(ih)"}, {"drop", "v(i)"}};
const WmPartKind os_page_io = {.name = "page store io", .methods = os_page_io_methods,
                               .method_count = WM_COUNT(os_page_io_methods)};
