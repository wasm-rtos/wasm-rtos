/*
 * Code stores (docs/decisions.md, 11): programs' decoded code kept as
 * code images (wasm-rtos-vm decision 15) in storage the processor reads,
 * so it needs no RAM. A store holds images one after the other, each after
 * a header, aligned to its erase size. The engine tells of every module it
 * loads, whoever loads it (wasm-rtos-vm decision 31): a program's, a task's
 * own, a loader's library. Its image is looked for then, by its bytes' size
 * and CRC-32, and mapped before its first instance; one that has none is
 * noted and gets it written when no task is ready.
 */
#include "os_kernel.h"

#include <stdlib.h>
#include <string.h>


/* "WRCI" */
#define OS_CODE_MAGIC 0x49435257U

typedef struct OsCodeHeader
{
    uint32_t magic;
    uint32_t program_size;
    uint32_t program_crc;
    uint32_t image_size;
} OsCodeHeader;

typedef struct OsCodeStoreSlot
{
    const OsCodeStore* store;
    uint32_t priority;
    /* Where the images end: from here on it is free. */
    uint32_t end;
    uint32_t images;
    uint32_t mapped;
} OsCodeStoreSlot;

/* A module loaded with no image found: its bytes, their CRC-32 once known. */
typedef struct OsCodeModule
{
    struct OsCodeModule* next;
    WmModule* module;
    const uint8_t* bytes;
    uint32_t size;
    uint32_t crc;
    uint8_t crc_known;
} OsCodeModule;

static OsCodeStoreSlot g_code_stores[OS_CODE_MAX_STORES];
static uint32_t g_code_store_count;
/* The modules that want an image, until it is written or they are freed. */
static OsCodeModule* g_code_wanted;

static void os_code_loaded(void* context, WmModule* module, const uint8_t* bytes, uint32_t size);
static void os_code_freed(void* context, WmModule* module);
static void os_code_shutdown(void);

static const OsCodeHooks g_code_hooks = {os_code_store_write_pending, os_code_shutdown};
static const WmCodeImages g_code_images = {&wm_code_images, NULL, os_code_loaded, os_code_freed};

static uint32_t os_code_align(const OsCodeStore* store, uint32_t offset)
{
    uint32_t unit = store->erase_size != 0U ? store->erase_size : 4U;
    return (offset + unit - 1U) / unit * unit;
}

static OsCodeStoreSlot* os_code_slot(const OsCodeStore* store)
{
    for (uint32_t i = 0U; i < g_code_store_count; ++i)
    {
        if (g_code_stores[i].store == store)
        {
            return &g_code_stores[i];
        }
    }
    return NULL;
}

/* The header at offset, or NULL where the images end. */
static const OsCodeHeader* os_code_header(const OsCodeStore* store, uint32_t offset)
{
    const OsCodeHeader* header;
    if (offset > store->size || store->size - offset < sizeof(OsCodeHeader) || (offset & 3U) != 0U)
    {
        return NULL;
    }
    header = (const OsCodeHeader*)(const void*)(store->base + offset);
    if (header->magic != OS_CODE_MAGIC || header->image_size > store->size - offset - sizeof(OsCodeHeader))
    {
        return NULL;
    }
    return header;
}

static void os_code_scan(OsCodeStoreSlot* slot)
{
    const OsCodeStore* store = slot->store;
    uint32_t offset = 0U;
    const OsCodeHeader* header;
    slot->images = 0U;
    while ((header = os_code_header(store, offset)) != NULL)
    {
        ++slot->images;
        offset = os_code_align(store, offset + (uint32_t)sizeof(OsCodeHeader) + header->image_size);
    }
    slot->end = offset;
}

OsStatus os_code_store_add(const OsCodeStore* store, uint32_t priority)
{
    OsCodeStoreSlot* slot;
    if (store == NULL || store->base == NULL || store->write == NULL || store->size < sizeof(OsCodeHeader) ||
        ((uintptr_t)store->base & 3U) != 0U || (store->erase_size != 0U && store->erase == NULL) ||
        (store->erase_size & 3U) != 0U)
    {
        return OS_STATUS_INVALID_ARGUMENT;
    }
    if (os_code_slot(store) != NULL)
    {
        return OS_STATUS_INVALID_ARGUMENT;
    }
    if (g_code_store_count == OS_CODE_MAX_STORES)
    {
        return OS_STATUS_OUT_OF_MEMORY;
    }
    /* Code images are the register loop's records (wasm-rtos-vm decision 29): a store attaches the loop. */
    if (wm_part_attach(&wm_fast) != NULL)
    {
        return OS_STATUS_UNSUPPORTED;
    }
    slot = &g_code_stores[g_code_store_count];
    memset(slot, 0, sizeof(*slot));
    slot->store = store;
    slot->priority = priority;
    os_code_scan(slot);
    /* Nothing is mapped yet: a store mostly full of images, some perhaps an older firmware's, starts afresh. */
    if (store->size - slot->end < store->size / 4U)
    {
        uint32_t whole = store->erase_size != 0U ? store->size / store->erase_size * store->erase_size : 0U;
        if (store->erase != NULL && store->erase(store->context, 0U, whole) != OS_STATUS_OK)
        {
            return OS_STATUS_ERROR;
        }
        if (store->erase == NULL)
        {
            /* RAM: a header no more is enough. */
            static const uint32_t zero = 0U;
            if (store->write(store->context, 0U, &zero, sizeof(zero)) != OS_STATUS_OK)
            {
                return OS_STATUS_ERROR;
            }
        }
        slot->end = 0U;
        slot->images = 0U;
    }
    /* The first store has the engine tell it of every module. */
    if (g_code_store_count == 0U && wm_part_attach(&g_code_images.part) != NULL)
    {
        return OS_STATUS_OUT_OF_MEMORY;
    }
    ++g_code_store_count;
    g_os.code = &g_code_hooks;
    return OS_STATUS_OK;
}

OsStatus os_code_store_priority(const OsCodeStore* store, uint32_t priority)
{
    OsCodeStoreSlot* slot = os_code_slot(store);
    if (slot == NULL)
    {
        return OS_STATUS_INVALID_ARGUMENT;
    }
    slot->priority = priority;
    return OS_STATUS_OK;
}

OsStatus os_code_store_get_stats(const OsCodeStore* store, OsCodeStoreStats* out_stats)
{
    const OsCodeStoreSlot* slot = os_code_slot(store);
    if (slot == NULL || out_stats == NULL)
    {
        return OS_STATUS_INVALID_ARGUMENT;
    }
    out_stats->priority = slot->priority;
    out_stats->size = store->size;
    out_stats->used = slot->end;
    out_stats->images = slot->images;
    out_stats->mapped = slot->mapped;
    return OS_STATUS_OK;
}

/* CRC-32 (the polynomial of zlib), a bit at a time: once a module's bytes, and only where it is looked for. */
static uint32_t os_code_crc(OsCodeModule* code)
{
    if (!code->crc_known)
    {
        uint32_t crc = 0xFFFFFFFFU;
        for (uint32_t i = 0U; i < code->size; ++i)
        {
            crc ^= code->bytes[i];
            for (int bit = 0; bit < 8; ++bit)
            {
                crc = (crc >> 1) ^ (0xEDB88320U & (0U - (crc & 1U)));
            }
        }
        code->crc = ~crc;
        code->crc_known = 1U;
    }
    return code->crc;
}

/* Stores by priority, the highest first. */
static uint32_t os_code_by_priority(OsCodeStoreSlot** out)
{
    for (uint32_t i = 0U; i < g_code_store_count; ++i)
    {
        uint32_t at = i;
        while (at > 0U && out[at - 1U]->priority < g_code_stores[i].priority)
        {
            out[at] = out[at - 1U];
            --at;
        }
        out[at] = &g_code_stores[i];
    }
    return g_code_store_count;
}

/* Map the module's image from the stores, by priority: 1 if one maps. */
static int os_code_find(OsCodeModule* code)
{
    OsCodeStoreSlot* order[OS_CODE_MAX_STORES];
    uint32_t count = os_code_by_priority(order);
    for (uint32_t i = 0U; i < count; ++i)
    {
        const OsCodeStore* store = order[i]->store;
        uint32_t offset = 0U;
        const OsCodeHeader* header;
        while ((header = os_code_header(store, offset)) != NULL)
        {
            /* The interpreter refuses an image of another build or module: the search goes on. */
            if (header->program_size == code->size && header->program_crc == os_code_crc(code) &&
                wm_code_image_map(code->module, store->base + offset + sizeof(OsCodeHeader), header->image_size) == NULL)
            {
                ++order[i]->mapped;
                return 1;
            }
            offset = os_code_align(store, offset + (uint32_t)sizeof(OsCodeHeader) + header->image_size);
        }
    }
    return 0;
}

/* The engine loaded a module: its image mapped, or it is noted to want one (no room to note it: none). */
static void os_code_loaded(void* context, WmModule* module, const uint8_t* bytes, uint32_t size)
{
    OsCodeModule code = {NULL, module, bytes, size, 0U, 0U};
    OsCodeModule* wanted;
    (void)context;
    if (os_code_find(&code) || (wanted = (OsCodeModule*)malloc(sizeof(*wanted))) == NULL)
    {
        return;
    }
    *wanted = code;
    wanted->next = g_code_wanted;
    g_code_wanted = wanted;
}

/* Unlinked from the modules that want an image, and freed. */
static void os_code_forget(OsCodeModule** at)
{
    OsCodeModule* code = *at;
    *at = code->next;
    free(code);
}

static void os_code_freed(void* context, WmModule* module)
{
    (void)context;
    for (OsCodeModule** at = &g_code_wanted; *at != NULL; at = &(*at)->next)
    {
        if ((*at)->module == module)
        {
            os_code_forget(at);
            return;
        }
    }
}

/* An image streamed into a store at a running offset, or only counted (store NULL). */
typedef struct OsCodeWriter
{
    const OsCodeStore* store;
    uint32_t offset;
    uint32_t size;
} OsCodeWriter;

static WmResult os_code_write(void* context, const void* data, uint32_t size)
{
    OsCodeWriter* writer = (OsCodeWriter*)context;
    if (writer->store != NULL &&
        writer->store->write(writer->store->context, writer->offset + writer->size, data, size) != OS_STATUS_OK)
    {
        return "exhaustion: the code store could not be written";
    }
    writer->size += size;
    return NULL;
}

/* The module's image written to the store with the highest priority that has room, and mapped. */
static void os_code_write_image(OsCodeModule* code)
{
    OsCodeStoreSlot* order[OS_CODE_MAX_STORES];
    uint32_t count = os_code_by_priority(order);
    OsCodeWriter counter = {NULL, 0U, 0U};
    WmModule* module = code->module;
    /* A module of the same bytes may have written it since. */
    if (os_code_find(code) || wm_code_image_write(module, os_code_write, &counter) != NULL)
    {
        return;
    }
    for (uint32_t i = 0U; i < count; ++i)
    {
        OsCodeStoreSlot* slot = order[i];
        const OsCodeStore* store = slot->store;
        uint32_t need = os_code_align(store, (uint32_t)sizeof(OsCodeHeader) + counter.size);
        OsCodeWriter writer = {store, slot->end + (uint32_t)sizeof(OsCodeHeader), 0U};
        OsCodeHeader header = {OS_CODE_MAGIC, code->size, os_code_crc(code), counter.size};
        if (store->size - slot->end < need)
        {
            continue;
        }
        if (store->erase != NULL && store->erase(store->context, slot->end, need) != OS_STATUS_OK)
        {
            continue;
        }
        /* The image first, then the header that makes it count. */
        if (wm_code_image_write(module, os_code_write, &writer) != NULL || writer.size != counter.size ||
            store->write(store->context, slot->end, &header, sizeof(header)) != OS_STATUS_OK)
        {
            continue;
        }
        slot->mapped += wm_code_image_map(module, store->base + slot->end + sizeof(OsCodeHeader), counter.size) == NULL;
        slot->end += need;
        ++slot->images;
        return;
    }
}

/* One image written: of a module that runs predecoded, which is known once its first instance is made. */
OsStatus os_code_store_write_pending(void)
{
    for (OsCodeModule** at = &g_code_wanted; *at != NULL; at = &(*at)->next)
    {
        if (wm_module_predecoded((*at)->module) == NULL)
        {
            /* Written and mapped, or none can be (no room): it is not tried again while the module is loaded. */
            os_code_write_image(*at);
            os_code_forget(at);
            return OS_STATUS_OK;
        }
    }
    return OS_STATUS_NO_READY_TASKS;
}

static void os_code_shutdown(void)
{
    (void)wm_part_detach(&g_code_images.part);
    while (g_code_wanted != NULL)
    {
        os_code_forget(&g_code_wanted);
    }
    memset(g_code_stores, 0, sizeof(g_code_stores));
    g_code_store_count = 0U;
    g_os.code = NULL;
}

/* ---- As parts (wm.h, WmPart) ------------------------------------------------------------------------------- */

static WmResult os_code_store_attach(const WmPart* part)
{
    return os_part_result(os_code_store_add((const OsCodeStore*)part, ((const OsCodeStore*)part)->priority));
}

const WmPartKind os_code_store = {"code store", os_code_store_attach, NULL};
