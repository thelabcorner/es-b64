/***************************************************************************
 * ESB64Native — WHATWG-exact base64 accelerator for the ESB64 library and
 * the ESPACK shared accelerator ("1" in the 1+n model).
 *
 * FREESTANDING build: no CRT, no SDK headers. Imports kernel32 only
 * (CreateFileW/WriteFile/CloseHandle/MultiByteToWideChar/VirtualAlloc/
 * VirtualFree - declared below by hand, the same pattern as the ArcFit
 * freestanding EXEs), own segmented growable arena allocator, own
 * memcpy/memset/strlen. Runs on any Windows x64 (>= Win10 2015; the build
 * targets x86-64-v2, no AVX2/FMA requirement at process startup). This slims
 * the DLL from ~107 KB (default MSVC CRT) to ~10-20 KB.
 *
 * ALLOCATOR (segmented growable arena): segment 0 is a 16 MiB static BSS
 * pool (zeroed, adds nothing to the file size - the common case never
 * touches the OS). Additional segments are VirtualAlloc'd on demand
 * (MEM_RESERVE|MEM_COMMIT, PAGE_READWRITE, rounded to 64 KiB) and
 * VirtualFree'd back to the OS the moment a non-static segment's in-use byte
 * count drops to zero. The host frees returned strings via ESFreeMem (==
 * espk_free) on ITS OWN GC schedule, so in a long-lived session buffers can
 * accumulate far beyond any fixed pool; growth segments make that harmless.
 * ESB64_ERR_NO_MEM (10004) now only fires on a true process-level OOM
 * (VirtualAlloc failure) - never on host buffer accumulation. See the
 * allocator section below for the full design.
 *
 * Build: powershell -ExecutionPolicy Bypass -File build.ps1
 *   (clang+lld with the ArcFit family flags; MSVC fallback - both link
 *   /nodefaultlib /entry:DllMain).
 *
 * Direct-interface ABI: pinned ESABI v0.3.0; every business method uses
 *   ESABI_DIRECT_FUNCTION(name).
 * Returned strings are UTF-8, allocated with espk_malloc, freed by the host
 * via ESFreeMem (== espk_free). Return ESABI_OK (0) on success; positive
 * custom codes >= 10000 for catchable errors; negative codes are fatal and
 * never returned.
 *
 * Methods:
 *   b64encode(s) -> base64 string            (WHATWG btoa semantics)
 *   b64decode(s) -> decoded byte string      (WHATWG atob semantics)
 *   b64decodeToFile(b64, path) -> length     (ESPACK extraction fast path:
 *      raw bytes written straight to disk — NUL-safe by construction)
 *
 * Channel constraints (measured on Illustrator 30.6.0): ESABI_TYPE_STRING returns
 * are C strings — a decoded payload containing NUL (0x00) would be truncated
 * by the host, so b64decode returns ESABI_TYPE_UNDEFINED as a sentinel for
 * NUL-containing outputs (the ESB64 facade falls back to its ES3 lane);
 * b64decodeToFile avoids the channel entirely. Inputs are additionally
 * guaranteed ASCII by the facade, so the UTF-8 boundary is byte-exact.
 *
 * Parity contract: validation and output must EXACTLY match the ESB64 ES3
 * lane (esb64/src/decode.ts decodeFast); the differential corpus runs in
 * both modes.
 ***************************************************************************/

#include <stddef.h>

#include <esabi/esabi.h>





/* ---- kernel32 imports (declared by hand; no windows.h - freestanding) ---- */

typedef unsigned long DWORD;
typedef int BOOL;
typedef void* HANDLE;
typedef void* LPVOID;
typedef HANDLE HINSTANCE;
typedef wchar_t WCHAR;

#define WINAPI __stdcall
#define TRUE 1
#define FALSE 0

#define INVALID_HANDLE_VALUE ((HANDLE)(long long)-1)
#define CP_UTF8 65001u
#define GENERIC_WRITE 0x40000000u
#define CREATE_ALWAYS 2u
#define FILE_ATTRIBUTE_NORMAL 0x80u

__declspec(dllimport) int __stdcall MultiByteToWideChar(
    unsigned int CodePage, DWORD dwFlags, const char* lpMultiByteStr,
    int cbMultiByte, wchar_t* lpWideCharStr, int cchWideChar);
__declspec(dllimport) HANDLE __stdcall CreateFileW(
    const wchar_t* lpFileName, DWORD dwDesiredAccess, DWORD dwShareMode,
    LPVOID lpSecurityAttributes, DWORD dwCreationDisposition,
    DWORD dwFlagsAndAttributes, HANDLE hTemplateFile);
__declspec(dllimport) BOOL __stdcall WriteFile(
    HANDLE hFile, const void* lpBuffer, DWORD nNumberOfBytesToWrite,
    DWORD* lpNumberOfBytesWritten, LPVOID lpOverlapped);
__declspec(dllimport) BOOL __stdcall CloseHandle(HANDLE hObject);
__declspec(dllimport) LPVOID __stdcall VirtualAlloc(
    LPVOID lpAddress, size_t dwSize, DWORD flAllocationType, DWORD flProtect);
__declspec(dllimport) BOOL __stdcall VirtualFree(
    LPVOID lpAddress, size_t dwSize, DWORD dwFreeType);

/* SRWLOCK is one pointer, initialized to zero (Windows ABI). */
__declspec(dllimport) void __stdcall AcquireSRWLockExclusive(void** lock);
__declspec(dllimport) void __stdcall ReleaseSRWLockExclusive(void** lock);
static void* g_arena_lock;
#define ESPK_ALLOCATED ((void*)1)

/* VirtualAlloc/VirtualFree flags (freestanding - no windows.h) */
#define MEM_COMMIT 0x1000u
#define MEM_RESERVE 0x2000u
#define MEM_RELEASE 0x8000u
#define PAGE_READWRITE 0x04u

/* catchable custom error codes (>= 10000, ThioUtils convention) */
#define ESB64_ERR_B64_INVALID 10001 /* atob: malformed input */
#define ESB64_ERR_B64_LATIN1  10002 /* btoa: non-Latin1 input */
#define ESB64_ERR_FILE_WRITE  10003 /* b64decodeToFile: cannot write the target */
#define ESB64_ERR_NO_MEM      10004 /* allocator failure (true OOM only:
                                       VirtualAlloc growth failed - the
                                       segmented arena has no fixed cap, so
                                       host buffer accumulation can no
                                       longer exhaust it; positive code:
                                       negative codes are fatal/uncatchable) */

/* ---- freestanding libc substitutes ---------------------------------------- */

static void* memcpy(void* dst, const void* src, size_t n)
{
    unsigned char* d = (unsigned char*)dst;
    const unsigned char* s = (const unsigned char*)src;
    while (n--) {
        *d++ = *s++;
    }
    return dst;
}

static void* memset(void* dst, int c, size_t n)
{
    unsigned char* d = (unsigned char*)dst;
    while (n--) {
        *d++ = (unsigned char)c;
    }
    return dst;
}

static size_t strlen(const char* s)
{
    const char* p = s;
    while (*p) {
        p++;
    }
    return (size_t)(p - s);
}

/*
 * Segmented growable arena (v2 allocator). Root cause this fixes: the host
 * frees returned ESABI_TYPE_STRING buffers via ESFreeMem on ITS OWN GC schedule,
 * so in a long-lived session the OLD fixed-pool first-fit allocator drained
 * its 16 MiB BSS pool and espk_malloc returned NULL -> ESB64_ERR_NO_MEM.
 *
 * Design:
 *   - Segment 0 is the existing static BSS pool (16 MiB, zero-initialized,
 *     no file footprint, no OS dependency - the common case never calls
 *     VirtualAlloc). It is never released.
 *   - Additional segments are VirtualAlloc'd on demand (MEM_RESERVE|
 *     MEM_COMMIT, PAGE_READWRITE) and each embeds its EspkSeg bookkeeping
 *     struct at the start of its region. Size = max(ESPK_GROW_SIZE, need +
 *     struct), rounded up to 64 KiB. There is NO cap on segment count - the
 *     arena grows as long as the process has address space.
 *   - espk_malloc order: (a) first-fit over the free list, (b) bump-allocate
 *     from the segment list (static/earlier segments first), (c) grow a new
 *     segment via VirtualAlloc. VirtualAlloc failure returns NULL -> 10004
 *     (now only on true process OOM, never host accumulation).
 *   - espk_free: validates the pointer belongs to a segment (8-aligned
 *     relative to the segment base), ignores foreign pointers and
 *     double-frees exactly as before, then inserts the block into the free
 *     list in ADDRESS ORDER, coalescing with adjacent free blocks ONLY when
 *     the neighbor is in the SAME segment (VirtualAlloc regions can be
 *     adjacent across allocations).
 *   - Per-segment in_use byte counter: +need on alloc, -h->size on free.
 *     When a non-static segment's in_use hits 0, all its free-list blocks
 *     are unlinked and the region is VirtualFree'd (MEM_RELEASE) - RSS
 *     returns to the baseline when the host GC frees everything.
 *   - Reuse splits large free extents and preserves sub-header remainders
 *     in the allocated extent. A single SRW lock protects allocator metadata.
 */
#define ESPK_POOL_SIZE (16u << 20)
#define ESPK_GROW_SIZE (32u << 20)
#define ESPK_ALIGN 8u
#define ESPK_SEG_MASK 0xFFFFu /* VirtualAlloc regions round up to 64 KiB */

/* ESPK_TEST_MAIN (stress hook at the bottom of this file) needs the
   allocator functions reachable from main(); the DLL build keeps them
   static. */
#ifdef ESPK_TEST_MAIN
#define ESPK_STATIC
#else
#define ESPK_STATIC static
#endif

typedef struct EspkHdr {
    size_t size;
    void* next;
} EspkHdr;

/* Per-segment bookkeeping. Growth segments embed their struct at the very
   start of the VirtualAlloc'd region (never handed out; the region dies with
   the segment, so the struct needs no separate storage or release). */
typedef struct EspkSeg {
    struct EspkSeg* next; /* next segment in the list (NULL for last) */
    unsigned char* base;  /* first byte of the user region (8-aligned) */
    size_t cap;           /* usable capacity of the user region */
    size_t bump;          /* bump cursor: next free offset within [0, cap) */
    size_t in_use;        /* bytes currently handed out to callers */
    int is_static;        /* nonzero for the BSS segment (never released) */
} EspkSeg;

#define SEGSTRUCT_ROUND ((sizeof(EspkSeg) + ESPK_ALIGN - 1) & \
                         ~(size_t)(ESPK_ALIGN - 1))

static union {
    unsigned char b[ESPK_POOL_SIZE];
    double align; /* 8-aligned pool base */
} g_pool_u;
#define g_pool (g_pool_u.b)
static EspkSeg g_seg0 = { NULL, g_pool, ESPK_POOL_SIZE, 0, 0, 1 };
static void* g_free = NULL;

/* is hdr inside seg's user region? (block headers live in [base, base+cap)) */
ESPK_STATIC int espk_seg_contains(EspkSeg* seg, const unsigned char* hdr)
{
    return hdr >= seg->base && hdr < seg->base + seg->cap;
}

/* segment owning a block HEADER address (free-list nodes), or NULL */
ESPK_STATIC EspkSeg* espk_seg_of_block(const unsigned char* hdr)
{
    EspkSeg* s;
    for (s = &g_seg0; s != NULL; s = s->next) {
        if (espk_seg_contains(s, hdr)) {
            return s;
        }
    }
    return NULL;
}

/* segment owning a USER pointer. A valid block start is at least
   sizeof(EspkHdr) into a segment and 8-aligned relative to its base; any
   other pointer (foreign, misaligned, inside a header) is not one of ours. */
ESPK_STATIC EspkSeg* espk_find_segment(const unsigned char* p)
{
    EspkSeg* s;
    for (s = &g_seg0; s != NULL; s = s->next) {
        if (p >= s->base && p < s->base + s->cap) {
            if (p >= s->base + sizeof(EspkHdr) &&
                ((size_t)(p - s->base) & (ESPK_ALIGN - 1)) == 0) {
                return s;
            }
            return NULL; /* inside a segment but not a valid block start */
        }
    }
    return NULL;
}

/* VirtualAlloc a new growth segment big enough for `need`, append it to the
   segment list, and return it; NULL on VirtualAlloc failure (true OOM). */
ESPK_STATIC EspkSeg* espk_grow_segment(size_t need)
{
    size_t rsize;
    unsigned char* region;
    EspkSeg* s;
    EspkSeg* tail;
    if (need > (size_t)-1 - SEGSTRUCT_ROUND - ESPK_SEG_MASK) return NULL;
    rsize = need + SEGSTRUCT_ROUND;
    if (rsize < ESPK_GROW_SIZE) {
        rsize = ESPK_GROW_SIZE;
    }
    rsize = (rsize + ESPK_SEG_MASK) & ~(size_t)ESPK_SEG_MASK;
    region = (unsigned char*)VirtualAlloc(NULL, rsize,
                                          MEM_COMMIT | MEM_RESERVE,
                                          PAGE_READWRITE);
    if (region == NULL) {
        return NULL;
    }
    s = (EspkSeg*)region;
    s->next = NULL;
    s->base = region + SEGSTRUCT_ROUND;
    s->cap = rsize - SEGSTRUCT_ROUND;
    s->bump = 0;
    s->in_use = 0;
    s->is_static = 0;
    for (tail = &g_seg0; tail->next != NULL; tail = tail->next) {
    }
    tail->next = s;
    return s;
}

/* Return a fully-free non-static segment to the OS: unlink every free-list
   block inside it (seg->in_use == 0 here, so no live blocks remain), unlink
   the segment, then VirtualFree the region (which also discards the embedded
   struct). */
ESPK_STATIC void espk_release_segment(EspkSeg* seg)
{
    EspkSeg* prev;
    EspkHdr** pp = (EspkHdr**)&g_free;
    EspkHdr* h;
    while (*pp != NULL) {
        h = (EspkHdr*)*pp;
        if (espk_seg_contains(seg, (unsigned char*)h)) {
            *pp = h->next;
        }
        else {
            pp = (EspkHdr**)&h->next;
        }
    }
    prev = &g_seg0;
    while (prev->next != NULL && prev->next != seg) {
        prev = prev->next;
    }
    if (prev->next == seg) {
        prev->next = seg->next;
    }
    VirtualFree(seg, 0, MEM_RELEASE);
}

/* allocator introspection (used by the ESPK_TEST_MAIN stress hook) */
ESPK_STATIC size_t espk_segment_count(void)
{
    size_t n = 0;
    EspkSeg* s;
    for (s = &g_seg0; s != NULL; s = s->next) {
        n++;
    }
    return n;
}

ESPK_STATIC size_t espk_total_capacity(void)
{
    size_t tot = 0;
    EspkSeg* s;
    for (s = &g_seg0; s != NULL; s = s->next) {
        tot += s->cap;
    }
    return tot;
}

static void* espk_malloc_locked(size_t n)
{
    size_t need;
    EspkHdr* h;
    EspkHdr** pp;
    EspkSeg* s;
    if (n > (size_t)-1 - sizeof(EspkHdr) - ESPK_ALIGN + 1) return NULL;
    if (!n) n=1;
    need=(n+sizeof(EspkHdr)+ESPK_ALIGN-1)&~(size_t)(ESPK_ALIGN-1);
    /* (a) first-fit over the free list */
    pp = (EspkHdr**)&g_free;
    while (*pp != NULL) {
        h = (EspkHdr*)*pp;
        if (h->size >= need) {
            size_t remainder=h->size-need;
            s=espk_seg_of_block((unsigned char*)h);
            if (remainder >= sizeof(EspkHdr)+ESPK_ALIGN) {
                EspkHdr* tail=(EspkHdr*)((unsigned char*)h+need);
                tail->size=remainder; tail->next=h->next;
                *pp=tail; h->size=need;
            } else *pp=h->next;
            h->next=ESPK_ALLOCATED;
            s->in_use+=h->size;
            return (void*)((unsigned char*)h + sizeof(EspkHdr));
        }
        pp = (EspkHdr**)&h->next;
    }
    /* (b) bump-allocate from segments (static/earlier segments first) */
    for (s = &g_seg0; s != NULL; s = s->next) {
        if (need <= s->cap - s->bump) {
            h = (EspkHdr*)(s->base + s->bump);
            s->bump += need;
            h->size = need;
            h->next = ESPK_ALLOCATED;
            s->in_use += need;
            return (void*)((unsigned char*)h + sizeof(EspkHdr));
        }
    }
    /* (c) grow: VirtualAlloc a new segment (failure = true OOM -> 10004) */
    s = espk_grow_segment(need);
    if (s == NULL) {
        return NULL;
    }
    h = (EspkHdr*)(s->base + s->bump);
    s->bump += need;
    h->size = need;
    h->next = ESPK_ALLOCATED;
    s->in_use += need;
    return (void*)((unsigned char*)h + sizeof(EspkHdr));
}

static void espk_free_locked(void* p)
{
    unsigned char* base;
    EspkHdr* h;
    EspkHdr* pred;
    EspkHdr* succ;
    EspkHdr** pp;
    EspkSeg* seg;
    if (p == NULL) {
        return;
    }
    base = (unsigned char*)p;
    /* Guards against host-side misuse of ESFreeMem (verified crash cause:
       an access violation in ntdll heap code when the host freed a pointer
       that is not one of ours - e.g. the static ESInitialize signature
       literal - or freed the same block twice). Anything outside every
       segment, misaligned, or already on the free list is ignored. */
    seg = espk_find_segment(base);
    if (seg == NULL) {
        return; /* foreign pointer */
    }
    h = (EspkHdr*)(base - sizeof(EspkHdr));
    /* Validate the allocated-state marker and bounds before reading/writing
       free-list state. Markers survive ordinary coalescing as non-live. */
    if ((size_t)((unsigned char*)h-seg->base)>=seg->bump ||
        seg->bump-(size_t)((unsigned char*)h-seg->base)<sizeof(EspkHdr)+ESPK_ALIGN ||
        h->next!=ESPK_ALLOCATED || h->size<sizeof(EspkHdr)+ESPK_ALIGN ||
        (h->size&(ESPK_ALIGN-1)) ||
        h->size>seg->bump-(size_t)((unsigned char*)h-seg->base) ||
        h->size>seg->in_use) return;
    seg->in_use -= h->size;
    /* address-ordered insert (pointer order via integer casts - regions from
       separate VirtualAlloc calls are unrelated objects) */
    pred = NULL;
    pp = (EspkHdr**)&g_free;
    while (*pp != NULL &&
           (unsigned long long)*pp < (unsigned long long)h) {
        pred = (EspkHdr*)*pp;
        pp = (EspkHdr**)&pred->next;
    }
    succ = (EspkHdr*)*pp;
    h->next = succ;
    *pp = h;
    /* coalesce with a same-segment predecessor ending exactly at h. h->size
       already includes the header (need rounds up n + sizeof(EspkHdr)), so
       the next block's header sits exactly at hdr + size - no extra gap. */
    if (pred != NULL &&
        (unsigned char*)pred + pred->size == (unsigned char*)h &&
        espk_seg_contains(seg, (unsigned char*)pred)) {
        pred->size += h->size;
        pred->next = h->next;
        h = pred;
    }
    /* coalesce with a same-segment successor starting exactly at h's end */
    if (h->next != NULL &&
        (unsigned char*)h + h->size == (unsigned char*)h->next &&
        espk_seg_contains(seg, (unsigned char*)h->next)) {
        EspkHdr* b = (EspkHdr*)h->next;
        h->size += b->size;
        h->next = b->next;
    }
    if (seg->in_use == 0 && !seg->is_static) {
        espk_release_segment(seg);
    }
}

ESPK_STATIC void* espk_malloc(size_t n)
{
    void* p;
    AcquireSRWLockExclusive(&g_arena_lock);
    p=espk_malloc_locked(n);
    ReleaseSRWLockExclusive(&g_arena_lock);
    return p;
}
ESPK_STATIC void espk_free(void* p)
{
    if (!p) return;
    AcquireSRWLockExclusive(&g_arena_lock);
    espk_free_locked(p);
    ReleaseSRWLockExclusive(&g_arena_lock);
}

/* ---- mandatory entry points ---- */

BOOL WINAPI DllMain(HINSTANCE hinst, DWORD reason, LPVOID reserved)
{
    (void)hinst;
    (void)reason;
    (void)reserved;
    return TRUE;
}

ESABI_INITIALIZE_FUNCTION
{
    (void)argv;
    (void)argc;
    return "b64encode_s,b64decode_s,b64decodeToFile_ss,b64encodeUtf8_s,b64decodeUtf8_s";
}

ESABI_VERSION_FUNCTION
{
    return 1;
}

ESABI_FREE_FUNCTION
{
    espk_free(pointer);
}

ESABI_TERMINATE_FUNCTION
{
}

/* ---- helpers ---- */

static char* dup_bytes(const unsigned char* p, size_t n)
{
    char* b = (char*)espk_malloc(n + 1);
    if (b != NULL) {
        memcpy(b, p, n);
        b[n] = '\0';
    }
    return b;
}

static const char b64_alphabet[] =
    "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

/* ---- branchless character classification table (bit-level) ----------------
 * T[c]: alphabet value 0-63, whitespace -2, '=' -3, anything else -1.
 * Invalid detection in the decode is branchless per quad: every valid value
 * is 0x00-0x3F, so `(v & 0x80) != 0` identifies -1/-2/-3 in one mask op
 * over the OR of a quad's values. */
static const signed char T[256] = {
    -1,-1,-1,-1,-1,-1,-1,-1,-1,-2,-2,-1,-2,-2,-1,-1,
    -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
    -2,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,62,-1,-1,-1,63,
    52,53,54,55,56,57,58,59,60,61,-1,-1,-1,-3,-1,-1,
    -1,0,1,2,3,4,5,6,7,8,9,10,11,12,13,14,
    15,16,17,18,19,20,21,22,23,24,25,-1,-1,-1,-1,-1,
    -1,26,27,28,29,30,31,32,33,34,35,36,37,38,39,40,
    41,42,43,44,45,46,47,48,49,50,51,-1,-1,-1,-1,-1,
    -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
    -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
    -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
    -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
    -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
    -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
    -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
    -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
};

#define IS_BAD(v) (((v) & 0x80) != 0)

/* Clean-first forgiving decode. No unconditional whitespace scan.
 * The vector kernel consumes only full input blocks and may write up to
 * 16 bytes for 12 logical output bytes. The destination is always an
 * n+1-byte scratch buffer, and o <= i even when compacting in place.
 * Any invalid vector block is rejected; the outer layer retries after
 * removing exactly WHATWG ASCII whitespace.
 * Muła/Lemire (2018), DOI:10.1145/3132709: packed multiply-add and shuffle.
 */
#if defined(__SSSE3__) && !defined(ESPK_DISABLE_SIMD)
#include <immintrin.h>
/* Nibble-class intersection is nonzero iff the byte is in the alphabet.
 * The offset lookup maps ASCII to sextets; '+' is the sole correction.
 * Packed multiply-add combines adjacent sextets; byte shuffle packs output.
 * See Muła and Lemire, ACM TWEB 2018, DOI 10.1145/3132709.
 */
#define B64_HI _mm_setr_epi8(0,0,1,2,4,8,4,8,0,0,0,0,0,0,0,0)
#define B64_LO _mm_setr_epi8(10,14,14,14,14,14,14,14,14,14,12,5,4,4,4,5)
#define B64_OFF _mm_setr_epi8(0,0,16,4,-65,-65,-71,-71,0,0,0,0,0,0,0,0)
#define B64_PACK _mm_setr_epi8(2,1,0,6,5,4,10,9,8,14,13,12,-1,-1,-1,-1)
static int decode16(const unsigned char* src, unsigned char* dst)
{
    __m128i x = _mm_loadu_si128((const __m128i*)src);
    __m128i m = _mm_set1_epi8(15);
    __m128i hi = _mm_and_si128(_mm_srli_epi16(x,4),m);
    __m128i lo = _mm_and_si128(x,m);
    __m128i valid = _mm_and_si128(_mm_shuffle_epi8(B64_HI,hi),
                                  _mm_shuffle_epi8(B64_LO,lo));
    __m128i v,t;
    if (_mm_movemask_epi8(_mm_cmpeq_epi8(valid,_mm_setzero_si128()))) return 0;
    v = _mm_add_epi8(x,_mm_shuffle_epi8(B64_OFF,hi));
    v = _mm_add_epi8(v,_mm_and_si128(_mm_cmpeq_epi8(x,_mm_set1_epi8('+')),_mm_set1_epi8(3)));
    t = _mm_maddubs_epi16(v,_mm_set1_epi16(0x0140));
    t = _mm_madd_epi16(t,_mm_set1_epi32(0x00011000));
    t = _mm_shuffle_epi8(t,B64_PACK);
    _mm_storeu_si128((__m128i*)dst,t);
    return 1;
}

/* Runtime dispatch checks both CPU features and OS-managed YMM state.
 * Only this loop is built with AVX2; the module baseline remains x86-64-v2.
 */
#if defined(__clang__) || defined(__GNUC__)
#include <cpuid.h>
#define ESPK_AVX2_DISPATCH 1
static int avx2_state;
static int cpu_has_avx2(void)
{
    int state = __atomic_load_n(&avx2_state, __ATOMIC_RELAXED);
    unsigned int a,b,c,d,lo,hi;
    int supported=0;
    if (state) return state==2;
    if (__get_cpuid_max(0,0)>=7) {
        __cpuid_count(1,0,a,b,c,d);
        if ((c & ((1u<<27)|(1u<<28)))==((1u<<27)|(1u<<28))) {
            __asm__ volatile("xgetbv" : "=a"(lo),"=d"(hi) : "c"(0));
            if ((lo&6u)==6u) {
                __cpuid_count(7,0,a,b,c,d);
                supported=(b&(1u<<5))!=0;
            }
        }
    }
    __atomic_store_n(&avx2_state,supported?2:1,__ATOMIC_RELAXED);
    return supported;
}
/* Immutable eight-byte removal permutations, shared by transport and whitespace. */
static const unsigned char esb64_compact8[256][8] = {
    {0,1,2,3,4,5,6,7},
    {1,2,3,4,5,6,7,128},
    {0,2,3,4,5,6,7,128},
    {2,3,4,5,6,7,128,128},
    {0,1,3,4,5,6,7,128},
    {1,3,4,5,6,7,128,128},
    {0,3,4,5,6,7,128,128},
    {3,4,5,6,7,128,128,128},
    {0,1,2,4,5,6,7,128},
    {1,2,4,5,6,7,128,128},
    {0,2,4,5,6,7,128,128},
    {2,4,5,6,7,128,128,128},
    {0,1,4,5,6,7,128,128},
    {1,4,5,6,7,128,128,128},
    {0,4,5,6,7,128,128,128},
    {4,5,6,7,128,128,128,128},
    {0,1,2,3,5,6,7,128},
    {1,2,3,5,6,7,128,128},
    {0,2,3,5,6,7,128,128},
    {2,3,5,6,7,128,128,128},
    {0,1,3,5,6,7,128,128},
    {1,3,5,6,7,128,128,128},
    {0,3,5,6,7,128,128,128},
    {3,5,6,7,128,128,128,128},
    {0,1,2,5,6,7,128,128},
    {1,2,5,6,7,128,128,128},
    {0,2,5,6,7,128,128,128},
    {2,5,6,7,128,128,128,128},
    {0,1,5,6,7,128,128,128},
    {1,5,6,7,128,128,128,128},
    {0,5,6,7,128,128,128,128},
    {5,6,7,128,128,128,128,128},
    {0,1,2,3,4,6,7,128},
    {1,2,3,4,6,7,128,128},
    {0,2,3,4,6,7,128,128},
    {2,3,4,6,7,128,128,128},
    {0,1,3,4,6,7,128,128},
    {1,3,4,6,7,128,128,128},
    {0,3,4,6,7,128,128,128},
    {3,4,6,7,128,128,128,128},
    {0,1,2,4,6,7,128,128},
    {1,2,4,6,7,128,128,128},
    {0,2,4,6,7,128,128,128},
    {2,4,6,7,128,128,128,128},
    {0,1,4,6,7,128,128,128},
    {1,4,6,7,128,128,128,128},
    {0,4,6,7,128,128,128,128},
    {4,6,7,128,128,128,128,128},
    {0,1,2,3,6,7,128,128},
    {1,2,3,6,7,128,128,128},
    {0,2,3,6,7,128,128,128},
    {2,3,6,7,128,128,128,128},
    {0,1,3,6,7,128,128,128},
    {1,3,6,7,128,128,128,128},
    {0,3,6,7,128,128,128,128},
    {3,6,7,128,128,128,128,128},
    {0,1,2,6,7,128,128,128},
    {1,2,6,7,128,128,128,128},
    {0,2,6,7,128,128,128,128},
    {2,6,7,128,128,128,128,128},
    {0,1,6,7,128,128,128,128},
    {1,6,7,128,128,128,128,128},
    {0,6,7,128,128,128,128,128},
    {6,7,128,128,128,128,128,128},
    {0,1,2,3,4,5,7,128},
    {1,2,3,4,5,7,128,128},
    {0,2,3,4,5,7,128,128},
    {2,3,4,5,7,128,128,128},
    {0,1,3,4,5,7,128,128},
    {1,3,4,5,7,128,128,128},
    {0,3,4,5,7,128,128,128},
    {3,4,5,7,128,128,128,128},
    {0,1,2,4,5,7,128,128},
    {1,2,4,5,7,128,128,128},
    {0,2,4,5,7,128,128,128},
    {2,4,5,7,128,128,128,128},
    {0,1,4,5,7,128,128,128},
    {1,4,5,7,128,128,128,128},
    {0,4,5,7,128,128,128,128},
    {4,5,7,128,128,128,128,128},
    {0,1,2,3,5,7,128,128},
    {1,2,3,5,7,128,128,128},
    {0,2,3,5,7,128,128,128},
    {2,3,5,7,128,128,128,128},
    {0,1,3,5,7,128,128,128},
    {1,3,5,7,128,128,128,128},
    {0,3,5,7,128,128,128,128},
    {3,5,7,128,128,128,128,128},
    {0,1,2,5,7,128,128,128},
    {1,2,5,7,128,128,128,128},
    {0,2,5,7,128,128,128,128},
    {2,5,7,128,128,128,128,128},
    {0,1,5,7,128,128,128,128},
    {1,5,7,128,128,128,128,128},
    {0,5,7,128,128,128,128,128},
    {5,7,128,128,128,128,128,128},
    {0,1,2,3,4,7,128,128},
    {1,2,3,4,7,128,128,128},
    {0,2,3,4,7,128,128,128},
    {2,3,4,7,128,128,128,128},
    {0,1,3,4,7,128,128,128},
    {1,3,4,7,128,128,128,128},
    {0,3,4,7,128,128,128,128},
    {3,4,7,128,128,128,128,128},
    {0,1,2,4,7,128,128,128},
    {1,2,4,7,128,128,128,128},
    {0,2,4,7,128,128,128,128},
    {2,4,7,128,128,128,128,128},
    {0,1,4,7,128,128,128,128},
    {1,4,7,128,128,128,128,128},
    {0,4,7,128,128,128,128,128},
    {4,7,128,128,128,128,128,128},
    {0,1,2,3,7,128,128,128},
    {1,2,3,7,128,128,128,128},
    {0,2,3,7,128,128,128,128},
    {2,3,7,128,128,128,128,128},
    {0,1,3,7,128,128,128,128},
    {1,3,7,128,128,128,128,128},
    {0,3,7,128,128,128,128,128},
    {3,7,128,128,128,128,128,128},
    {0,1,2,7,128,128,128,128},
    {1,2,7,128,128,128,128,128},
    {0,2,7,128,128,128,128,128},
    {2,7,128,128,128,128,128,128},
    {0,1,7,128,128,128,128,128},
    {1,7,128,128,128,128,128,128},
    {0,7,128,128,128,128,128,128},
    {7,128,128,128,128,128,128,128},
    {0,1,2,3,4,5,6,128},
    {1,2,3,4,5,6,128,128},
    {0,2,3,4,5,6,128,128},
    {2,3,4,5,6,128,128,128},
    {0,1,3,4,5,6,128,128},
    {1,3,4,5,6,128,128,128},
    {0,3,4,5,6,128,128,128},
    {3,4,5,6,128,128,128,128},
    {0,1,2,4,5,6,128,128},
    {1,2,4,5,6,128,128,128},
    {0,2,4,5,6,128,128,128},
    {2,4,5,6,128,128,128,128},
    {0,1,4,5,6,128,128,128},
    {1,4,5,6,128,128,128,128},
    {0,4,5,6,128,128,128,128},
    {4,5,6,128,128,128,128,128},
    {0,1,2,3,5,6,128,128},
    {1,2,3,5,6,128,128,128},
    {0,2,3,5,6,128,128,128},
    {2,3,5,6,128,128,128,128},
    {0,1,3,5,6,128,128,128},
    {1,3,5,6,128,128,128,128},
    {0,3,5,6,128,128,128,128},
    {3,5,6,128,128,128,128,128},
    {0,1,2,5,6,128,128,128},
    {1,2,5,6,128,128,128,128},
    {0,2,5,6,128,128,128,128},
    {2,5,6,128,128,128,128,128},
    {0,1,5,6,128,128,128,128},
    {1,5,6,128,128,128,128,128},
    {0,5,6,128,128,128,128,128},
    {5,6,128,128,128,128,128,128},
    {0,1,2,3,4,6,128,128},
    {1,2,3,4,6,128,128,128},
    {0,2,3,4,6,128,128,128},
    {2,3,4,6,128,128,128,128},
    {0,1,3,4,6,128,128,128},
    {1,3,4,6,128,128,128,128},
    {0,3,4,6,128,128,128,128},
    {3,4,6,128,128,128,128,128},
    {0,1,2,4,6,128,128,128},
    {1,2,4,6,128,128,128,128},
    {0,2,4,6,128,128,128,128},
    {2,4,6,128,128,128,128,128},
    {0,1,4,6,128,128,128,128},
    {1,4,6,128,128,128,128,128},
    {0,4,6,128,128,128,128,128},
    {4,6,128,128,128,128,128,128},
    {0,1,2,3,6,128,128,128},
    {1,2,3,6,128,128,128,128},
    {0,2,3,6,128,128,128,128},
    {2,3,6,128,128,128,128,128},
    {0,1,3,6,128,128,128,128},
    {1,3,6,128,128,128,128,128},
    {0,3,6,128,128,128,128,128},
    {3,6,128,128,128,128,128,128},
    {0,1,2,6,128,128,128,128},
    {1,2,6,128,128,128,128,128},
    {0,2,6,128,128,128,128,128},
    {2,6,128,128,128,128,128,128},
    {0,1,6,128,128,128,128,128},
    {1,6,128,128,128,128,128,128},
    {0,6,128,128,128,128,128,128},
    {6,128,128,128,128,128,128,128},
    {0,1,2,3,4,5,128,128},
    {1,2,3,4,5,128,128,128},
    {0,2,3,4,5,128,128,128},
    {2,3,4,5,128,128,128,128},
    {0,1,3,4,5,128,128,128},
    {1,3,4,5,128,128,128,128},
    {0,3,4,5,128,128,128,128},
    {3,4,5,128,128,128,128,128},
    {0,1,2,4,5,128,128,128},
    {1,2,4,5,128,128,128,128},
    {0,2,4,5,128,128,128,128},
    {2,4,5,128,128,128,128,128},
    {0,1,4,5,128,128,128,128},
    {1,4,5,128,128,128,128,128},
    {0,4,5,128,128,128,128,128},
    {4,5,128,128,128,128,128,128},
    {0,1,2,3,5,128,128,128},
    {1,2,3,5,128,128,128,128},
    {0,2,3,5,128,128,128,128},
    {2,3,5,128,128,128,128,128},
    {0,1,3,5,128,128,128,128},
    {1,3,5,128,128,128,128,128},
    {0,3,5,128,128,128,128,128},
    {3,5,128,128,128,128,128,128},
    {0,1,2,5,128,128,128,128},
    {1,2,5,128,128,128,128,128},
    {0,2,5,128,128,128,128,128},
    {2,5,128,128,128,128,128,128},
    {0,1,5,128,128,128,128,128},
    {1,5,128,128,128,128,128,128},
    {0,5,128,128,128,128,128,128},
    {5,128,128,128,128,128,128,128},
    {0,1,2,3,4,128,128,128},
    {1,2,3,4,128,128,128,128},
    {0,2,3,4,128,128,128,128},
    {2,3,4,128,128,128,128,128},
    {0,1,3,4,128,128,128,128},
    {1,3,4,128,128,128,128,128},
    {0,3,4,128,128,128,128,128},
    {3,4,128,128,128,128,128,128},
    {0,1,2,4,128,128,128,128},
    {1,2,4,128,128,128,128,128},
    {0,2,4,128,128,128,128,128},
    {2,4,128,128,128,128,128,128},
    {0,1,4,128,128,128,128,128},
    {1,4,128,128,128,128,128,128},
    {0,4,128,128,128,128,128,128},
    {4,128,128,128,128,128,128,128},
    {0,1,2,3,128,128,128,128},
    {1,2,3,128,128,128,128,128},
    {0,2,3,128,128,128,128,128},
    {2,3,128,128,128,128,128,128},
    {0,1,3,128,128,128,128,128},
    {1,3,128,128,128,128,128,128},
    {0,3,128,128,128,128,128,128},
    {3,128,128,128,128,128,128,128},
    {0,1,2,128,128,128,128,128},
    {1,2,128,128,128,128,128,128},
    {0,2,128,128,128,128,128,128},
    {2,128,128,128,128,128,128,128},
    {0,1,128,128,128,128,128,128},
    {1,128,128,128,128,128,128,128},
    {0,128,128,128,128,128,128,128},
    {128,128,128,128,128,128,128,128},
};

__attribute__((target("avx2")))
static int decode_avx2_prefix(const unsigned char* src, size_t body,
                              unsigned char* dst, size_t* consumed)
{
    size_t i=0,o=0;
    const __m256i m = _mm256_set1_epi8(15);
    const __m256i ht = _mm256_broadcastsi128_si256(B64_HI);
    const __m256i lt = _mm256_broadcastsi128_si256(B64_LO);
    const __m256i ot = _mm256_broadcastsi128_si256(B64_OFF);
    const __m256i pt = _mm256_broadcastsi128_si256(B64_PACK);
    while (body-i >= 32) {
        __m256i x = _mm256_loadu_si256((const __m256i*)(src+i));
        __m256i hi = _mm256_and_si256(_mm256_srli_epi16(x,4),m);
        __m256i lo = _mm256_and_si256(x,m);
        __m256i valid = _mm256_and_si256(_mm256_shuffle_epi8(ht,hi),
                                         _mm256_shuffle_epi8(lt,lo));
        __m256i v,t;
        if (_mm256_movemask_epi8(_mm256_cmpeq_epi8(valid,_mm256_setzero_si256()))) return 0;
        v = _mm256_add_epi8(x,_mm256_shuffle_epi8(ot,hi));
        v = _mm256_add_epi8(v,_mm256_and_si256(_mm256_cmpeq_epi8(x,_mm256_set1_epi8('+')),_mm256_set1_epi8(3)));
        t = _mm256_maddubs_epi16(v,_mm256_set1_epi16(0x0140));
        t = _mm256_madd_epi16(t,_mm256_set1_epi32(0x00011000));
        t = _mm256_shuffle_epi8(t,pt);
        _mm_storeu_si128((__m128i*)(dst+o),_mm256_castsi256_si128(t));
        _mm_storeu_si128((__m128i*)(dst+o+12),_mm256_extracti128_si256(t,1));
        i+=32; o+=24;
    }
    *consumed=i;
    return 1;
}
#endif
#endif

static long decode_clean(const unsigned char* src, size_t n, unsigned char* out, size_t* outlen)
{
    size_t body = n, i = 0, o = 0;
    if ((n & 3) == 1) return ESB64_ERR_B64_INVALID;
    if ((n & 3) == 0 && n && src[n-1] == '=') {
        body--;
        if (body && src[body-1] == '=') body--;
    }
    if ((body & 3) == 1) return ESB64_ERR_B64_INVALID;
#if defined(__SSSE3__) && !defined(ESPK_DISABLE_SIMD)
#if defined(ESPK_AVX2_DISPATCH)
    if (body >= 256 && cpu_has_avx2()) {
        if (!decode_avx2_prefix(src,body,out,&i)) return ESB64_ERR_B64_INVALID;
        o = (i/4)*3;
    }
#endif
    while (body - i >= 16) {
        if (!decode16(src+i,out+o)) return ESB64_ERR_B64_INVALID;
        i += 16; o += 12;
    }
#endif
    while (body - i >= 4) {
        int a = T[src[i]], b = T[src[i+1]], c = T[src[i+2]], d = T[src[i+3]];
        if (IS_BAD(a|b|c|d)) return ESB64_ERR_B64_INVALID;
        out[o++] = (unsigned char)((a<<2)|(b>>4));
        out[o++] = (unsigned char)((b<<4)|(c>>2));
        out[o++] = (unsigned char)((c<<6)|d);
        i += 4;
    }
    if (body-i == 2) {
        int a = T[src[i]], b = T[src[i+1]];
        if (IS_BAD(a|b)) return ESB64_ERR_B64_INVALID;
        out[o++] = (unsigned char)((a<<2)|(b>>4));
    } else if (body-i == 3) {
        int a = T[src[i]], b = T[src[i+1]], c = T[src[i+2]];
        if (IS_BAD(a|b|c)) return ESB64_ERR_B64_INVALID;
        out[o++] = (unsigned char)((a<<2)|(b>>4));
        out[o++] = (unsigned char)((b<<4)|(c>>2));
    }
    *outlen = o;
    return ESABI_OK;
}

/* WHATWG ASCII whitespace: HT, LF, FF, CR, SPACE, never VT.
 * Compact only the fallback path, preserving clean-path validation and
 * non-whitespace invalid characters for decode_clean to reject.
 * Each block stores at most its input length; the n+1 scratch is sufficient.
 */
#if defined(ESPK_AVX2_DISPATCH)
static unsigned whitespace_mask16(__m128i x)
{
    __m128i range=_mm_and_si128(_mm_cmpgt_epi8(x,_mm_set1_epi8(8)),
                                _mm_cmpgt_epi8(_mm_set1_epi8(14),x));
    range=_mm_andnot_si128(_mm_cmpeq_epi8(x,_mm_set1_epi8(11)),range);
    return (unsigned)_mm_movemask_epi8(_mm_or_si128(range,_mm_cmpeq_epi8(x,_mm_set1_epi8(32))));
}
static size_t compact16(__m128i x,unsigned mask,unsigned char* out)
{
    unsigned l=mask&255u,h=mask>>8;
    unsigned k=8u-(unsigned)__builtin_popcount(l);
    __m128i a,b;
    if (!mask) {
        _mm_storeu_si128((__m128i*)out,x);
        return 16;
    }
    a=_mm_shuffle_epi8(x,_mm_loadl_epi64((const __m128i*)esb64_compact8[l]));
    b=_mm_shuffle_epi8(_mm_srli_si128(x,8),_mm_loadl_epi64((const __m128i*)esb64_compact8[h]));
    _mm_storel_epi64((__m128i*)out,a);
    _mm_storel_epi64((__m128i*)(out+k),b);
    return k+8u-(unsigned)__builtin_popcount(h);
}
__attribute__((target("avx2")))
static void compact_ws_avx2(const unsigned char* in,size_t n,unsigned char* out,size_t* pos,size_t* written)
{
    size_t i=*pos,o=*written;
    const __m256i c8=_mm256_set1_epi8(8),c14=_mm256_set1_epi8(14),
                  c11=_mm256_set1_epi8(11),c32=_mm256_set1_epi8(32);
    while (n-i>=32) {
        __m256i x=_mm256_loadu_si256((const __m256i*)(in+i));
        __m256i range=_mm256_and_si256(_mm256_cmpgt_epi8(x,c8),_mm256_cmpgt_epi8(c14,x));
        unsigned mask;
        range=_mm256_andnot_si256(_mm256_cmpeq_epi8(x,c11),range);
        mask=(unsigned)_mm256_movemask_epi8(_mm256_or_si256(range,_mm256_cmpeq_epi8(x,c32)));
        if (!mask) {
            _mm256_storeu_si256((__m256i*)(out+o),x);
            o+=32;
        } else {
            o+=compact16(_mm256_castsi256_si128(x),mask&65535u,out+o);
            o+=compact16(_mm256_extracti128_si256(x,1),mask>>16,out+o);
        }
        i+=32;
    }
    *pos=i; *written=o;
}
#endif
static size_t compact_whitespace(const unsigned char* in,size_t n,unsigned char* out)
{
    size_t i=0,o=0;
#if defined(ESPK_AVX2_DISPATCH)
    if (n>=256 && cpu_has_avx2()) compact_ws_avx2(in,n,out,&i,&o);
    while (n-i>=16) {
        __m128i x=_mm_loadu_si128((const __m128i*)(in+i));
        o+=compact16(x,whitespace_mask16(x),out+o);
        i+=16;
    }
#endif
    for (;i<n;i++) if (T[in[i]]!=-2) out[o++]=in[i];
    return o;
}

static long b64_decode_raw(const char* in, size_t n, unsigned char** outp, size_t* outlenp)
{
    unsigned char* buf;
    long rc;
    size_t sn;
    if (n == (size_t)-1) return ESB64_ERR_NO_MEM;
    buf = (unsigned char*)espk_malloc(n+1);
    if (!buf) return ESB64_ERR_NO_MEM;
    rc = decode_clean((const unsigned char*)in,n,buf,outlenp);
    if (rc != ESABI_OK) {
        sn = compact_whitespace((const unsigned char*)in,n,buf);
        if (sn != n) rc = decode_clean(buf,sn,buf,outlenp);
    }
    if (rc != ESABI_OK) { espk_free(buf); return rc; }
    *outp = buf;
    return ESABI_OK;
}

/* ASCII/NUL-free decoded bytes can be returned directly through ESABI.
 * For high bytes, count first and allocate exactly the UTF-8 length.
 * NUL causes immediate fallback with no wasted transcoding allocation.
 */
/* SIMD transport classification and expansion. Each Latin1 byte yields
 * exactly 1+(c>>7) UTF-8 bytes. Count high bytes and detect NUL together.
 * The returned buffer may alias raw when high==0, never when NUL is set.
 * For expansion, 16-byte stores are permitted only with >=8 remaining
 * input bytes after the 16-byte block, guaranteeing >=8 spare output
 * bytes even for the least-expanding tail. No allocation padding needed.
 */
#if defined(ESPK_AVX2_DISPATCH)
static const unsigned char utf8_pack8[256][16] = {
    {0,2,4,6,8,10,12,14,128,128,128,128,128,128,128,128},
    {0,1,2,4,6,8,10,12,14,128,128,128,128,128,128,128},
    {0,2,3,4,6,8,10,12,14,128,128,128,128,128,128,128},
    {0,1,2,3,4,6,8,10,12,14,128,128,128,128,128,128},
    {0,2,4,5,6,8,10,12,14,128,128,128,128,128,128,128},
    {0,1,2,4,5,6,8,10,12,14,128,128,128,128,128,128},
    {0,2,3,4,5,6,8,10,12,14,128,128,128,128,128,128},
    {0,1,2,3,4,5,6,8,10,12,14,128,128,128,128,128},
    {0,2,4,6,7,8,10,12,14,128,128,128,128,128,128,128},
    {0,1,2,4,6,7,8,10,12,14,128,128,128,128,128,128},
    {0,2,3,4,6,7,8,10,12,14,128,128,128,128,128,128},
    {0,1,2,3,4,6,7,8,10,12,14,128,128,128,128,128},
    {0,2,4,5,6,7,8,10,12,14,128,128,128,128,128,128},
    {0,1,2,4,5,6,7,8,10,12,14,128,128,128,128,128},
    {0,2,3,4,5,6,7,8,10,12,14,128,128,128,128,128},
    {0,1,2,3,4,5,6,7,8,10,12,14,128,128,128,128},
    {0,2,4,6,8,9,10,12,14,128,128,128,128,128,128,128},
    {0,1,2,4,6,8,9,10,12,14,128,128,128,128,128,128},
    {0,2,3,4,6,8,9,10,12,14,128,128,128,128,128,128},
    {0,1,2,3,4,6,8,9,10,12,14,128,128,128,128,128},
    {0,2,4,5,6,8,9,10,12,14,128,128,128,128,128,128},
    {0,1,2,4,5,6,8,9,10,12,14,128,128,128,128,128},
    {0,2,3,4,5,6,8,9,10,12,14,128,128,128,128,128},
    {0,1,2,3,4,5,6,8,9,10,12,14,128,128,128,128},
    {0,2,4,6,7,8,9,10,12,14,128,128,128,128,128,128},
    {0,1,2,4,6,7,8,9,10,12,14,128,128,128,128,128},
    {0,2,3,4,6,7,8,9,10,12,14,128,128,128,128,128},
    {0,1,2,3,4,6,7,8,9,10,12,14,128,128,128,128},
    {0,2,4,5,6,7,8,9,10,12,14,128,128,128,128,128},
    {0,1,2,4,5,6,7,8,9,10,12,14,128,128,128,128},
    {0,2,3,4,5,6,7,8,9,10,12,14,128,128,128,128},
    {0,1,2,3,4,5,6,7,8,9,10,12,14,128,128,128},
    {0,2,4,6,8,10,11,12,14,128,128,128,128,128,128,128},
    {0,1,2,4,6,8,10,11,12,14,128,128,128,128,128,128},
    {0,2,3,4,6,8,10,11,12,14,128,128,128,128,128,128},
    {0,1,2,3,4,6,8,10,11,12,14,128,128,128,128,128},
    {0,2,4,5,6,8,10,11,12,14,128,128,128,128,128,128},
    {0,1,2,4,5,6,8,10,11,12,14,128,128,128,128,128},
    {0,2,3,4,5,6,8,10,11,12,14,128,128,128,128,128},
    {0,1,2,3,4,5,6,8,10,11,12,14,128,128,128,128},
    {0,2,4,6,7,8,10,11,12,14,128,128,128,128,128,128},
    {0,1,2,4,6,7,8,10,11,12,14,128,128,128,128,128},
    {0,2,3,4,6,7,8,10,11,12,14,128,128,128,128,128},
    {0,1,2,3,4,6,7,8,10,11,12,14,128,128,128,128},
    {0,2,4,5,6,7,8,10,11,12,14,128,128,128,128,128},
    {0,1,2,4,5,6,7,8,10,11,12,14,128,128,128,128},
    {0,2,3,4,5,6,7,8,10,11,12,14,128,128,128,128},
    {0,1,2,3,4,5,6,7,8,10,11,12,14,128,128,128},
    {0,2,4,6,8,9,10,11,12,14,128,128,128,128,128,128},
    {0,1,2,4,6,8,9,10,11,12,14,128,128,128,128,128},
    {0,2,3,4,6,8,9,10,11,12,14,128,128,128,128,128},
    {0,1,2,3,4,6,8,9,10,11,12,14,128,128,128,128},
    {0,2,4,5,6,8,9,10,11,12,14,128,128,128,128,128},
    {0,1,2,4,5,6,8,9,10,11,12,14,128,128,128,128},
    {0,2,3,4,5,6,8,9,10,11,12,14,128,128,128,128},
    {0,1,2,3,4,5,6,8,9,10,11,12,14,128,128,128},
    {0,2,4,6,7,8,9,10,11,12,14,128,128,128,128,128},
    {0,1,2,4,6,7,8,9,10,11,12,14,128,128,128,128},
    {0,2,3,4,6,7,8,9,10,11,12,14,128,128,128,128},
    {0,1,2,3,4,6,7,8,9,10,11,12,14,128,128,128},
    {0,2,4,5,6,7,8,9,10,11,12,14,128,128,128,128},
    {0,1,2,4,5,6,7,8,9,10,11,12,14,128,128,128},
    {0,2,3,4,5,6,7,8,9,10,11,12,14,128,128,128},
    {0,1,2,3,4,5,6,7,8,9,10,11,12,14,128,128},
    {0,2,4,6,8,10,12,13,14,128,128,128,128,128,128,128},
    {0,1,2,4,6,8,10,12,13,14,128,128,128,128,128,128},
    {0,2,3,4,6,8,10,12,13,14,128,128,128,128,128,128},
    {0,1,2,3,4,6,8,10,12,13,14,128,128,128,128,128},
    {0,2,4,5,6,8,10,12,13,14,128,128,128,128,128,128},
    {0,1,2,4,5,6,8,10,12,13,14,128,128,128,128,128},
    {0,2,3,4,5,6,8,10,12,13,14,128,128,128,128,128},
    {0,1,2,3,4,5,6,8,10,12,13,14,128,128,128,128},
    {0,2,4,6,7,8,10,12,13,14,128,128,128,128,128,128},
    {0,1,2,4,6,7,8,10,12,13,14,128,128,128,128,128},
    {0,2,3,4,6,7,8,10,12,13,14,128,128,128,128,128},
    {0,1,2,3,4,6,7,8,10,12,13,14,128,128,128,128},
    {0,2,4,5,6,7,8,10,12,13,14,128,128,128,128,128},
    {0,1,2,4,5,6,7,8,10,12,13,14,128,128,128,128},
    {0,2,3,4,5,6,7,8,10,12,13,14,128,128,128,128},
    {0,1,2,3,4,5,6,7,8,10,12,13,14,128,128,128},
    {0,2,4,6,8,9,10,12,13,14,128,128,128,128,128,128},
    {0,1,2,4,6,8,9,10,12,13,14,128,128,128,128,128},
    {0,2,3,4,6,8,9,10,12,13,14,128,128,128,128,128},
    {0,1,2,3,4,6,8,9,10,12,13,14,128,128,128,128},
    {0,2,4,5,6,8,9,10,12,13,14,128,128,128,128,128},
    {0,1,2,4,5,6,8,9,10,12,13,14,128,128,128,128},
    {0,2,3,4,5,6,8,9,10,12,13,14,128,128,128,128},
    {0,1,2,3,4,5,6,8,9,10,12,13,14,128,128,128},
    {0,2,4,6,7,8,9,10,12,13,14,128,128,128,128,128},
    {0,1,2,4,6,7,8,9,10,12,13,14,128,128,128,128},
    {0,2,3,4,6,7,8,9,10,12,13,14,128,128,128,128},
    {0,1,2,3,4,6,7,8,9,10,12,13,14,128,128,128},
    {0,2,4,5,6,7,8,9,10,12,13,14,128,128,128,128},
    {0,1,2,4,5,6,7,8,9,10,12,13,14,128,128,128},
    {0,2,3,4,5,6,7,8,9,10,12,13,14,128,128,128},
    {0,1,2,3,4,5,6,7,8,9,10,12,13,14,128,128},
    {0,2,4,6,8,10,11,12,13,14,128,128,128,128,128,128},
    {0,1,2,4,6,8,10,11,12,13,14,128,128,128,128,128},
    {0,2,3,4,6,8,10,11,12,13,14,128,128,128,128,128},
    {0,1,2,3,4,6,8,10,11,12,13,14,128,128,128,128},
    {0,2,4,5,6,8,10,11,12,13,14,128,128,128,128,128},
    {0,1,2,4,5,6,8,10,11,12,13,14,128,128,128,128},
    {0,2,3,4,5,6,8,10,11,12,13,14,128,128,128,128},
    {0,1,2,3,4,5,6,8,10,11,12,13,14,128,128,128},
    {0,2,4,6,7,8,10,11,12,13,14,128,128,128,128,128},
    {0,1,2,4,6,7,8,10,11,12,13,14,128,128,128,128},
    {0,2,3,4,6,7,8,10,11,12,13,14,128,128,128,128},
    {0,1,2,3,4,6,7,8,10,11,12,13,14,128,128,128},
    {0,2,4,5,6,7,8,10,11,12,13,14,128,128,128,128},
    {0,1,2,4,5,6,7,8,10,11,12,13,14,128,128,128},
    {0,2,3,4,5,6,7,8,10,11,12,13,14,128,128,128},
    {0,1,2,3,4,5,6,7,8,10,11,12,13,14,128,128},
    {0,2,4,6,8,9,10,11,12,13,14,128,128,128,128,128},
    {0,1,2,4,6,8,9,10,11,12,13,14,128,128,128,128},
    {0,2,3,4,6,8,9,10,11,12,13,14,128,128,128,128},
    {0,1,2,3,4,6,8,9,10,11,12,13,14,128,128,128},
    {0,2,4,5,6,8,9,10,11,12,13,14,128,128,128,128},
    {0,1,2,4,5,6,8,9,10,11,12,13,14,128,128,128},
    {0,2,3,4,5,6,8,9,10,11,12,13,14,128,128,128},
    {0,1,2,3,4,5,6,8,9,10,11,12,13,14,128,128},
    {0,2,4,6,7,8,9,10,11,12,13,14,128,128,128,128},
    {0,1,2,4,6,7,8,9,10,11,12,13,14,128,128,128},
    {0,2,3,4,6,7,8,9,10,11,12,13,14,128,128,128},
    {0,1,2,3,4,6,7,8,9,10,11,12,13,14,128,128},
    {0,2,4,5,6,7,8,9,10,11,12,13,14,128,128,128},
    {0,1,2,4,5,6,7,8,9,10,11,12,13,14,128,128},
    {0,2,3,4,5,6,7,8,9,10,11,12,13,14,128,128},
    {0,1,2,3,4,5,6,7,8,9,10,11,12,13,14,128},
    {0,2,4,6,8,10,12,14,15,128,128,128,128,128,128,128},
    {0,1,2,4,6,8,10,12,14,15,128,128,128,128,128,128},
    {0,2,3,4,6,8,10,12,14,15,128,128,128,128,128,128},
    {0,1,2,3,4,6,8,10,12,14,15,128,128,128,128,128},
    {0,2,4,5,6,8,10,12,14,15,128,128,128,128,128,128},
    {0,1,2,4,5,6,8,10,12,14,15,128,128,128,128,128},
    {0,2,3,4,5,6,8,10,12,14,15,128,128,128,128,128},
    {0,1,2,3,4,5,6,8,10,12,14,15,128,128,128,128},
    {0,2,4,6,7,8,10,12,14,15,128,128,128,128,128,128},
    {0,1,2,4,6,7,8,10,12,14,15,128,128,128,128,128},
    {0,2,3,4,6,7,8,10,12,14,15,128,128,128,128,128},
    {0,1,2,3,4,6,7,8,10,12,14,15,128,128,128,128},
    {0,2,4,5,6,7,8,10,12,14,15,128,128,128,128,128},
    {0,1,2,4,5,6,7,8,10,12,14,15,128,128,128,128},
    {0,2,3,4,5,6,7,8,10,12,14,15,128,128,128,128},
    {0,1,2,3,4,5,6,7,8,10,12,14,15,128,128,128},
    {0,2,4,6,8,9,10,12,14,15,128,128,128,128,128,128},
    {0,1,2,4,6,8,9,10,12,14,15,128,128,128,128,128},
    {0,2,3,4,6,8,9,10,12,14,15,128,128,128,128,128},
    {0,1,2,3,4,6,8,9,10,12,14,15,128,128,128,128},
    {0,2,4,5,6,8,9,10,12,14,15,128,128,128,128,128},
    {0,1,2,4,5,6,8,9,10,12,14,15,128,128,128,128},
    {0,2,3,4,5,6,8,9,10,12,14,15,128,128,128,128},
    {0,1,2,3,4,5,6,8,9,10,12,14,15,128,128,128},
    {0,2,4,6,7,8,9,10,12,14,15,128,128,128,128,128},
    {0,1,2,4,6,7,8,9,10,12,14,15,128,128,128,128},
    {0,2,3,4,6,7,8,9,10,12,14,15,128,128,128,128},
    {0,1,2,3,4,6,7,8,9,10,12,14,15,128,128,128},
    {0,2,4,5,6,7,8,9,10,12,14,15,128,128,128,128},
    {0,1,2,4,5,6,7,8,9,10,12,14,15,128,128,128},
    {0,2,3,4,5,6,7,8,9,10,12,14,15,128,128,128},
    {0,1,2,3,4,5,6,7,8,9,10,12,14,15,128,128},
    {0,2,4,6,8,10,11,12,14,15,128,128,128,128,128,128},
    {0,1,2,4,6,8,10,11,12,14,15,128,128,128,128,128},
    {0,2,3,4,6,8,10,11,12,14,15,128,128,128,128,128},
    {0,1,2,3,4,6,8,10,11,12,14,15,128,128,128,128},
    {0,2,4,5,6,8,10,11,12,14,15,128,128,128,128,128},
    {0,1,2,4,5,6,8,10,11,12,14,15,128,128,128,128},
    {0,2,3,4,5,6,8,10,11,12,14,15,128,128,128,128},
    {0,1,2,3,4,5,6,8,10,11,12,14,15,128,128,128},
    {0,2,4,6,7,8,10,11,12,14,15,128,128,128,128,128},
    {0,1,2,4,6,7,8,10,11,12,14,15,128,128,128,128},
    {0,2,3,4,6,7,8,10,11,12,14,15,128,128,128,128},
    {0,1,2,3,4,6,7,8,10,11,12,14,15,128,128,128},
    {0,2,4,5,6,7,8,10,11,12,14,15,128,128,128,128},
    {0,1,2,4,5,6,7,8,10,11,12,14,15,128,128,128},
    {0,2,3,4,5,6,7,8,10,11,12,14,15,128,128,128},
    {0,1,2,3,4,5,6,7,8,10,11,12,14,15,128,128},
    {0,2,4,6,8,9,10,11,12,14,15,128,128,128,128,128},
    {0,1,2,4,6,8,9,10,11,12,14,15,128,128,128,128},
    {0,2,3,4,6,8,9,10,11,12,14,15,128,128,128,128},
    {0,1,2,3,4,6,8,9,10,11,12,14,15,128,128,128},
    {0,2,4,5,6,8,9,10,11,12,14,15,128,128,128,128},
    {0,1,2,4,5,6,8,9,10,11,12,14,15,128,128,128},
    {0,2,3,4,5,6,8,9,10,11,12,14,15,128,128,128},
    {0,1,2,3,4,5,6,8,9,10,11,12,14,15,128,128},
    {0,2,4,6,7,8,9,10,11,12,14,15,128,128,128,128},
    {0,1,2,4,6,7,8,9,10,11,12,14,15,128,128,128},
    {0,2,3,4,6,7,8,9,10,11,12,14,15,128,128,128},
    {0,1,2,3,4,6,7,8,9,10,11,12,14,15,128,128},
    {0,2,4,5,6,7,8,9,10,11,12,14,15,128,128,128},
    {0,1,2,4,5,6,7,8,9,10,11,12,14,15,128,128},
    {0,2,3,4,5,6,7,8,9,10,11,12,14,15,128,128},
    {0,1,2,3,4,5,6,7,8,9,10,11,12,14,15,128},
    {0,2,4,6,8,10,12,13,14,15,128,128,128,128,128,128},
    {0,1,2,4,6,8,10,12,13,14,15,128,128,128,128,128},
    {0,2,3,4,6,8,10,12,13,14,15,128,128,128,128,128},
    {0,1,2,3,4,6,8,10,12,13,14,15,128,128,128,128},
    {0,2,4,5,6,8,10,12,13,14,15,128,128,128,128,128},
    {0,1,2,4,5,6,8,10,12,13,14,15,128,128,128,128},
    {0,2,3,4,5,6,8,10,12,13,14,15,128,128,128,128},
    {0,1,2,3,4,5,6,8,10,12,13,14,15,128,128,128},
    {0,2,4,6,7,8,10,12,13,14,15,128,128,128,128,128},
    {0,1,2,4,6,7,8,10,12,13,14,15,128,128,128,128},
    {0,2,3,4,6,7,8,10,12,13,14,15,128,128,128,128},
    {0,1,2,3,4,6,7,8,10,12,13,14,15,128,128,128},
    {0,2,4,5,6,7,8,10,12,13,14,15,128,128,128,128},
    {0,1,2,4,5,6,7,8,10,12,13,14,15,128,128,128},
    {0,2,3,4,5,6,7,8,10,12,13,14,15,128,128,128},
    {0,1,2,3,4,5,6,7,8,10,12,13,14,15,128,128},
    {0,2,4,6,8,9,10,12,13,14,15,128,128,128,128,128},
    {0,1,2,4,6,8,9,10,12,13,14,15,128,128,128,128},
    {0,2,3,4,6,8,9,10,12,13,14,15,128,128,128,128},
    {0,1,2,3,4,6,8,9,10,12,13,14,15,128,128,128},
    {0,2,4,5,6,8,9,10,12,13,14,15,128,128,128,128},
    {0,1,2,4,5,6,8,9,10,12,13,14,15,128,128,128},
    {0,2,3,4,5,6,8,9,10,12,13,14,15,128,128,128},
    {0,1,2,3,4,5,6,8,9,10,12,13,14,15,128,128},
    {0,2,4,6,7,8,9,10,12,13,14,15,128,128,128,128},
    {0,1,2,4,6,7,8,9,10,12,13,14,15,128,128,128},
    {0,2,3,4,6,7,8,9,10,12,13,14,15,128,128,128},
    {0,1,2,3,4,6,7,8,9,10,12,13,14,15,128,128},
    {0,2,4,5,6,7,8,9,10,12,13,14,15,128,128,128},
    {0,1,2,4,5,6,7,8,9,10,12,13,14,15,128,128},
    {0,2,3,4,5,6,7,8,9,10,12,13,14,15,128,128},
    {0,1,2,3,4,5,6,7,8,9,10,12,13,14,15,128},
    {0,2,4,6,8,10,11,12,13,14,15,128,128,128,128,128},
    {0,1,2,4,6,8,10,11,12,13,14,15,128,128,128,128},
    {0,2,3,4,6,8,10,11,12,13,14,15,128,128,128,128},
    {0,1,2,3,4,6,8,10,11,12,13,14,15,128,128,128},
    {0,2,4,5,6,8,10,11,12,13,14,15,128,128,128,128},
    {0,1,2,4,5,6,8,10,11,12,13,14,15,128,128,128},
    {0,2,3,4,5,6,8,10,11,12,13,14,15,128,128,128},
    {0,1,2,3,4,5,6,8,10,11,12,13,14,15,128,128},
    {0,2,4,6,7,8,10,11,12,13,14,15,128,128,128,128},
    {0,1,2,4,6,7,8,10,11,12,13,14,15,128,128,128},
    {0,2,3,4,6,7,8,10,11,12,13,14,15,128,128,128},
    {0,1,2,3,4,6,7,8,10,11,12,13,14,15,128,128},
    {0,2,4,5,6,7,8,10,11,12,13,14,15,128,128,128},
    {0,1,2,4,5,6,7,8,10,11,12,13,14,15,128,128},
    {0,2,3,4,5,6,7,8,10,11,12,13,14,15,128,128},
    {0,1,2,3,4,5,6,7,8,10,11,12,13,14,15,128},
    {0,2,4,6,8,9,10,11,12,13,14,15,128,128,128,128},
    {0,1,2,4,6,8,9,10,11,12,13,14,15,128,128,128},
    {0,2,3,4,6,8,9,10,11,12,13,14,15,128,128,128},
    {0,1,2,3,4,6,8,9,10,11,12,13,14,15,128,128},
    {0,2,4,5,6,8,9,10,11,12,13,14,15,128,128,128},
    {0,1,2,4,5,6,8,9,10,11,12,13,14,15,128,128},
    {0,2,3,4,5,6,8,9,10,11,12,13,14,15,128,128},
    {0,1,2,3,4,5,6,8,9,10,11,12,13,14,15,128},
    {0,2,4,6,7,8,9,10,11,12,13,14,15,128,128,128},
    {0,1,2,4,6,7,8,9,10,11,12,13,14,15,128,128},
    {0,2,3,4,6,7,8,9,10,11,12,13,14,15,128,128},
    {0,1,2,3,4,6,7,8,9,10,11,12,13,14,15,128},
    {0,2,4,5,6,7,8,9,10,11,12,13,14,15,128,128},
    {0,1,2,4,5,6,7,8,9,10,11,12,13,14,15,128},
    {0,2,3,4,5,6,7,8,9,10,11,12,13,14,15,128},
    {0,1,2,3,4,5,6,7,8,9,10,11,12,13,14,15},
};

__attribute__((target("avx2")))
static int count_transport_avx2(const unsigned char* raw,size_t n,size_t* pos,size_t* high)
{
    size_t i=0,h=0;
    const __m256i z=_mm256_setzero_si256();
    while (n-i>=32) {
        __m256i x=_mm256_loadu_si256((const __m256i*)(raw+i));
        if (_mm256_movemask_epi8(_mm256_cmpeq_epi8(x,z))) return 0;
        h+=(unsigned)__builtin_popcount((unsigned)_mm256_movemask_epi8(x));
        i+=32;
    }
    *pos=i; *high=h;
    return 1;
}
static int count_transport_simd(const unsigned char* raw,size_t n,size_t* pos,size_t* high)
{
    size_t i=*pos,h=*high;
    const __m128i z=_mm_setzero_si128();
    while (n-i>=16) {
        __m128i x=_mm_loadu_si128((const __m128i*)(raw+i));
        if (_mm_movemask_epi8(_mm_cmpeq_epi8(x,z))) return 0;
        h+=(unsigned)__builtin_popcount((unsigned)_mm_movemask_epi8(x));
        i+=16;
    }
    *pos=i; *high=h;
    return 1;
}
/* Widen 8 Latin1 bytes, construct a little-endian UTF-8 pair, and
 * retain the original low byte for ASCII. Permute away ASCII pad bytes.
 * Each high bit selects the corresponding second byte in the table.
 */
static __m128i expand8_utf8(__m128i x,unsigned mask)
{
    __m128i pair=_mm_or_si128(_mm_slli_epi16(_mm_and_si128(x,_mm_set1_epi16(63)),8),
                              _mm_or_si128(_mm_srli_epi16(x,6),_mm_set1_epi16((short)0x80c0)));
    __m128i ascii=_mm_cmpgt_epi16(_mm_set1_epi16(128),x);
    pair=_mm_blendv_epi8(pair,x,ascii);
    return _mm_shuffle_epi8(pair,_mm_loadu_si128((const __m128i*)utf8_pack8[mask]));
}
static void expand_transport_ssse3(const unsigned char* raw,size_t n,char* out,size_t* pos,size_t* written)
{
    size_t i=*pos,o=*written;
    const __m128i z=_mm_setzero_si128();
    while (n-i>=24) {
        __m128i x=_mm_loadu_si128((const __m128i*)(raw+i));
        unsigned mask=(unsigned)_mm_movemask_epi8(x);
        if (!mask) {
            _mm_storeu_si128((__m128i*)(out+o),x);
            o+=16;
        } else {
            unsigned l=mask&255u,h=mask>>8;
            _mm_storeu_si128((__m128i*)(out+o),expand8_utf8(_mm_unpacklo_epi8(x,z),l));
            o+=8+(unsigned)__builtin_popcount(l);
            _mm_storeu_si128((__m128i*)(out+o),expand8_utf8(_mm_unpackhi_epi8(x,z),h));
            o+=8+(unsigned)__builtin_popcount(h);
        }
        i+=16;
    }
    *pos=i; *written=o;
}
__attribute__((target("avx2")))
static void expand_transport_avx2(const unsigned char* raw,size_t n,char* out,size_t* pos,size_t* written)
{
    size_t i=*pos,o=*written;
    while (n-i>=24) {
        __m128i x=_mm_loadu_si128((const __m128i*)(raw+i));
        unsigned mask=(unsigned)_mm_movemask_epi8(x);
        if (!mask) {
            _mm_storeu_si128((__m128i*)(out+o),x);
            o+=16;
        } else {
            unsigned l=mask&255u,h=mask>>8;
            __m256i v=_mm256_cvtepu8_epi16(x);
            __m256i pair=_mm256_or_si256(_mm256_slli_epi16(_mm256_and_si256(v,_mm256_set1_epi16(63)),8),
                                        _mm256_or_si256(_mm256_srli_epi16(v,6),_mm256_set1_epi16((short)0x80c0)));
            __m256i ascii=_mm256_cmpgt_epi16(_mm256_set1_epi16(128),v);
            __m256i ctl=_mm256_set_m128i(_mm_loadu_si128((const __m128i*)utf8_pack8[h]),
                                         _mm_loadu_si128((const __m128i*)utf8_pack8[l]));
            pair=_mm256_shuffle_epi8(_mm256_blendv_epi8(pair,v,ascii),ctl);
            _mm_storeu_si128((__m128i*)(out+o),_mm256_castsi256_si128(pair));
            o+=8+(unsigned)__builtin_popcount(l);
            _mm_storeu_si128((__m128i*)(out+o),_mm256_extracti128_si256(pair,1));
            o+=8+(unsigned)__builtin_popcount(h);
        }
        i+=16;
    }
    *pos=i; *written=o;
}
#endif

/* Shared scalar tails are also the entire MSVC/non-SIMD lane. */
static int count_transport(const unsigned char* raw,size_t n,size_t* high)
{
    size_t i=0,h=0;
#if defined(ESPK_AVX2_DISPATCH)
    if (n>=256 && cpu_has_avx2()) {
        if (!count_transport_avx2(raw,n,&i,&h)) return 0;
    }
    if (!count_transport_simd(raw,n,&i,&h)) return 0;
#endif
    for (;i<n;i++) {
        if (!raw[i]) return 0;
        h+=raw[i]>>7;
    }
    *high=h;
    return 1;
}
static size_t expand_transport(const unsigned char* raw,size_t n,char* out)
{
    size_t i=0,o=0;
#if defined(ESPK_AVX2_DISPATCH)
    if (n>=256 && cpu_has_avx2()) expand_transport_avx2(raw,n,out,&i,&o);
    else expand_transport_ssse3(raw,n,out,&i,&o);
#endif
    for (;i<n;i++) {
        unsigned char c=raw[i];
        if (c<128) out[o++]=(char)c;
        else {
            out[o++]=(char)(0xc0|(c>>6));
            out[o++]=(char)(0x80|(c&63));
        }
    }
    out[o]=0;
    return o;
}

static long b64_decode_whatwg(const char* in, size_t n, char** outp,
                              size_t* outlenp, int* has_nul)
{
    unsigned char* raw = NULL;
    size_t o = 0, high = 0;
    long rc = b64_decode_raw(in,n,&raw,&o);
    char* utf8;
    if (rc != ESABI_OK) return rc;
    if (!count_transport(raw,o,&high)) {
        espk_free(raw);
        *has_nul = 1; *outp = NULL; *outlenp = 0;
        return ESABI_OK;
    }
    *has_nul = 0;
    *outlenp = o;
    if (!high) {
        raw[o] = 0;
        *outp = (char*)raw;
        return ESABI_OK;
    }
    if (o > (size_t)-1 - high - 1) { espk_free(raw); return ESB64_ERR_NO_MEM; }
    utf8 = (char*)espk_malloc(o+high+1);
    if (!utf8) { espk_free(raw); return ESB64_ERR_NO_MEM; }
    (void)expand_transport(raw,o,utf8);
    espk_free(raw);
    *outp = utf8;
    return ESABI_OK;
}

/* b64decode(s) -> decoded string, or undefined when the output contains NUL. */
ESABI_DIRECT_FUNCTION(b64decode)
{
    long rc;
    char* out = NULL;
    size_t outlen = 0;
    int has_nul = 0;
        if (argc != 1 || argv[0].type != ESABI_TYPE_STRING) {
        return ESABI_ERR_BAD_ARGUMENTS;
    }
    rc = b64_decode_whatwg(argv[0].payload.string_value, strlen(argv[0].payload.string_value),
                           &out, &outlen, &has_nul);
    if (rc != ESABI_OK) {
        return rc;
    }
    if (has_nul) {
        esabi_value_set_undefined(retval); /* sentinel: facade falls back to ES3 */
        return ESABI_OK;
    }
    esabi_value_set_string(retval, out);
    return ESABI_OK;
}

/*
 * b64decodeToFile(b64, outPath) -> decoded length (ESABI_TYPE_INTEGER).
 * The ESPACK extraction fast path: decodes WHATWG-exactly and writes the
 * RAW bytes directly to outPath via CreateFileW/WriteFile (kernel32, no
 * CRT) - no string channel, NUL-safe by construction. The caller (espack
 * loader) verifies the returned length against the expected payload size
 * and falls back to the JSX lane on any error code.
 * Errors: 10001 invalid base64, 10003 cannot write the target file.
 */
ESABI_DIRECT_FUNCTION(b64decodeToFile)
{
    unsigned char* out = NULL;
    size_t outlen = 0;
    long rc;
    wchar_t* wpath;
    int wlen;
    HANDLE h;
    DWORD written = 0;
    BOOL ok;
    if (argc != 2 || argv[0].type != ESABI_TYPE_STRING || argv[1].type != ESABI_TYPE_STRING) {
        return ESABI_ERR_BAD_ARGUMENTS;
    }
    rc = b64_decode_raw(argv[0].payload.string_value, strlen(argv[0].payload.string_value),
                        &out, &outlen);
    if (rc != ESABI_OK) {
        return rc;
    }
    /* File return value is signed 32-bit and WriteFile takes DWORD.
     * Reject unrepresentable lengths before opening/truncating the target. */
    if (outlen > 0x7fffffffu) {
        espk_free(out);
        return ESB64_ERR_FILE_WRITE;
    }
    wlen = MultiByteToWideChar(CP_UTF8, 0, argv[1].payload.string_value, -1, NULL, 0);
    if (wlen <= 0) {
        espk_free(out);
        return ESB64_ERR_FILE_WRITE;
    }
    wpath = (wchar_t*)espk_malloc((size_t)wlen * sizeof(wchar_t));
    if (wpath == NULL) {
        espk_free(out);
        return ESB64_ERR_NO_MEM;
    }
    MultiByteToWideChar(CP_UTF8, 0, argv[1].payload.string_value, -1, wpath, wlen);
    h = CreateFileW(wpath, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS,
                    FILE_ATTRIBUTE_NORMAL, NULL);
    espk_free(wpath);
    if (h == INVALID_HANDLE_VALUE) {
        espk_free(out);
        return ESB64_ERR_FILE_WRITE;
    }
    ok = WriteFile(h, out, (DWORD)outlen, &written, NULL);
    CloseHandle(h);
    espk_free(out);
    if (!ok || (size_t)written != outlen) {
        return ESB64_ERR_FILE_WRITE;
    }
    esabi_value_set_i32(retval, (esabi_i32)outlen);
    return ESABI_OK;
}

/*
 * WHATWG btoa encode. The input arrives as UTF-8 of code units the facade
 * has guaranteed to be Latin1 and NUL-free, so each unit is either one byte
 * (0x01-0x7F) or a two-byte UTF-8 pair (0xC2/0xC3 + 0x80-0xBF). Recover the
 * units, then base64-encode with padding.
 */
#define ESPK_HIGH 0x8080808080808080ull
static size_t encode_scalar_tail(const unsigned char *p,size_t n,char *out)
{
    size_t i=0,o=0;
    while (n-i>=3) {
        unsigned long v=((unsigned long)p[i]<<16)|((unsigned long)p[i+1]<<8)|p[i+2];
        out[o++]=b64_alphabet[(v>>18)&63]; out[o++]=b64_alphabet[(v>>12)&63];
        out[o++]=b64_alphabet[(v>>6)&63]; out[o++]=b64_alphabet[v&63];
        i+=3;
    }
    if (n-i==1) {
        unsigned long v=(unsigned long)p[i]<<16;
        out[o++]=b64_alphabet[(v>>18)&63]; out[o++]=b64_alphabet[(v>>12)&63];
        out[o++]='='; out[o++]='=';
    } else if (n-i==2) {
        unsigned long v=((unsigned long)p[i]<<16)|((unsigned long)p[i+1]<<8);
        out[o++]=b64_alphabet[(v>>18)&63]; out[o++]=b64_alphabet[(v>>12)&63];
        out[o++]=b64_alphabet[(v>>6)&63]; out[o++]='=';
    }
    out[o]=0;
    return o;
}
#if defined(ESPK_AVX2_DISPATCH)
/* SIMD encoder: Muła and Lemire, ACM TWEB 2018, DOI 10.1145/3132709.
 * Reshuffle/translation technique also appears in aklomp/base64.
 * Copyright (c) 2005-2007 Nick Galbreath
 * Copyright (c) 2015-2018 Wojciech Muła
 * Copyright (c) 2016-2017 Matthieu Darbois
 * Copyright (c) 2013-2022 Alfred Klomp
 * All rights reserved.
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions are met:
 * Redistributions of source code must retain the above copyright notice,
 * this list of conditions and the following disclaimer.
 * Redistributions in binary form must reproduce the above copyright notice,
 * this list of conditions and the following disclaimer in the documentation
 * and/or other materials provided with the distribution.
 * THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS "AS IS"
 * AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE
 * IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE
 * ARE DISCLAIMED. IN NO EVENT SHALL THE COPYRIGHT HOLDER OR CONTRIBUTORS BE
 * LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR
 * CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF
 * SUBSTITUTE GOODS OR SERVICES; LOSS OF USE, DATA, OR PROFITS; OR BUSINESS
 * INTERRUPTION) HOWEVER CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN
 * CONTRACT, STRICT LIABILITY, OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE)
 * ARISING IN ANY WAY OUT OF THE USE OF THIS SOFTWARE, EVEN IF ADVISED OF THE
 * POSSIBILITY OF SUCH DAMAGE.
 */
static int encode_ascii_only(const unsigned char *p, size_t n)
{
    size_t i=0;
    while (n-i>=32) {
        unsigned long long a,b,c,d;
        __builtin_memcpy(&a,p+i,8); __builtin_memcpy(&b,p+i+8,8);
        __builtin_memcpy(&c,p+i+16,8); __builtin_memcpy(&d,p+i+24,8);
        if ((a|b|c|d)&0x8080808080808080ull) return 0;
        i+=32;
    }
    while (n-i>=8) {
        unsigned long long a;
        __builtin_memcpy(&a,p+i,8);
        if (a&0x8080808080808080ull) return 0;
        i+=8;
    }
    while (i<n) if (p[i++]&128) return 0;
    return 1;
}

/* Latin1 transport accepts only ASCII and C2/C3 + continuation.
 * A carry links adjacent 16-byte blocks; invalid leads, continuations,
 * truncated pairs and non-Latin1 code points are rejected before use.
 * The n+1 scratch allocation bounds every 8-byte overlapping store.
 */
static long encode_recover_latin1(const unsigned char *in,size_t n,
                                 unsigned char *units,size_t *un)
{
    size_t i=0,o=0;
    unsigned carry=0,carry3=0;
    const __m128i c2=_mm_set1_epi8((char)0xc2),c3=_mm_set1_epi8((char)0xc3);
    const __m128i hi2=_mm_set1_epi8((char)0xc0),cmask=_mm_set1_epi8((char)0x80);
    const __m128i bit6=_mm_set1_epi8(0x40);
    while (n-i>=16) {
        __m128i x=_mm_loadu_si128((const __m128i*)(in+i));
        unsigned high=(unsigned)_mm_movemask_epi8(x);
        unsigned lm,cm,h3,l,h,k;
        __m128i eq3,le,prev3,v,r1,r2;
        if (!high) {
            if (carry) return ESB64_ERR_B64_LATIN1;
            _mm_storeu_si128((__m128i*)(units+o),x);
            i+=16; o+=16; continue;
        }
        eq3=_mm_cmpeq_epi8(x,c3);
        le=_mm_or_si128(_mm_cmpeq_epi8(x,c2),eq3);
        lm=(unsigned)_mm_movemask_epi8(le);
        cm=(unsigned)_mm_movemask_epi8(_mm_cmpeq_epi8(_mm_and_si128(x,hi2),cmask));
        if (high!=(lm|cm) || cm!=(((lm<<1)|carry)&65535u)) return ESB64_ERR_B64_LATIN1;
        h3=(unsigned)_mm_movemask_epi8(eq3);
        prev3=_mm_or_si128(_mm_slli_si128(eq3,1),_mm_cvtsi32_si128((int)(carry3*255u)));
        v=_mm_or_si128(x,_mm_and_si128(prev3,bit6));
        l=lm&255u; h=lm>>8; k=8u-(unsigned)__builtin_popcount(l);
        r1=_mm_shuffle_epi8(v,_mm_loadl_epi64((const __m128i*)esb64_compact8[l]));
        r2=_mm_shuffle_epi8(_mm_srli_si128(v,8),_mm_loadl_epi64((const __m128i*)esb64_compact8[h]));
        _mm_storel_epi64((__m128i*)(units+o),r1);
        _mm_storel_epi64((__m128i*)(units+o+k),r2);
        o+=k+8u-(unsigned)__builtin_popcount(h); i+=16;
        carry=lm>>15; carry3=h3>>15;
    }
    if (carry) {
        if (i==n || in[i]<128 || in[i]>191) return ESB64_ERR_B64_LATIN1;
        units[o++]=in[i++]|(carry3?0x40:0);
    }
    while (i<n) {
        unsigned char c=in[i];
        if (c<128) { units[o++]=c; i++; }
        else if ((c==0xc2||c==0xc3) && n-i>=2 && in[i+1]>=128 && in[i+1]<=191) {
            units[o++]=in[i+1]|(c==0xc3?0x40:0); i+=2;
        } else return ESB64_ERR_B64_LATIN1;
    }
    *un=o;
    return ESABI_OK;
}

#define B64_ENC_SHUFFLE _mm_setr_epi8(1,0,2,1,4,3,5,4,7,6,8,7,10,9,11,10)
#define B64_ENC_OFFSETS _mm_setr_epi8(65,71,-4,-4,-4,-4,-4,-4,-4,-4,-4,-4,-19,-16,0,0)
static __m128i encode12(__m128i x)
{
    __m128i a,b,v,index;
    x=_mm_shuffle_epi8(x,B64_ENC_SHUFFLE);
    a=_mm_mulhi_epu16(_mm_and_si128(x,_mm_set1_epi32(0x0fc0fc00)),_mm_set1_epi32(0x04000040));
    b=_mm_mullo_epi16(_mm_and_si128(x,_mm_set1_epi32(0x003f03f0)),_mm_set1_epi32(0x01000010));
    v=_mm_or_si128(a,b);
    index=_mm_subs_epu8(v,_mm_set1_epi8(51));
    index=_mm_sub_epi8(index,_mm_cmpgt_epi8(v,_mm_set1_epi8(25)));
    return _mm_add_epi8(v,_mm_shuffle_epi8(B64_ENC_OFFSETS,index));
}
static size_t encode_ssse3(const unsigned char *p,size_t n,char *out)
{
    size_t i=0,o=0;
    while (n-i>=16) {
        _mm_storeu_si128((__m128i*)(out+o),encode12(_mm_loadu_si128((const __m128i*)(p+i))));
        i+=12; o+=16;
    }
    return o+encode_scalar_tail(p+i,n-i,out+o);
}
__attribute__((target("avx2")))
static size_t encode_avx2(const unsigned char *p,size_t n,char *out)
{
    size_t i=0,o=0;
    const __m256i sh=_mm256_broadcastsi128_si256(B64_ENC_SHUFFLE);
    const __m256i offsets=_mm256_broadcastsi128_si256(B64_ENC_OFFSETS);
    while (n-i>=28) {
        __m256i a,b,v,index;
        __m256i x=_mm256_set_m128i(_mm_loadu_si128((const __m128i*)(p+i+12)),
                                  _mm_loadu_si128((const __m128i*)(p+i)));
        x=_mm256_shuffle_epi8(x,sh);
        a=_mm256_mulhi_epu16(_mm256_and_si256(x,_mm256_set1_epi32(0x0fc0fc00)),_mm256_set1_epi32(0x04000040));
        b=_mm256_mullo_epi16(_mm256_and_si256(x,_mm256_set1_epi32(0x003f03f0)),_mm256_set1_epi32(0x01000010));
        v=_mm256_or_si256(a,b);
        index=_mm256_subs_epu8(v,_mm256_set1_epi8(51));
        index=_mm256_sub_epi8(index,_mm256_cmpgt_epi8(v,_mm256_set1_epi8(25)));
        v=_mm256_add_epi8(v,_mm256_shuffle_epi8(offsets,index));
        _mm256_storeu_si256((__m256i*)(out+o),v);
        i+=24; o+=32;
    }
    return o+encode_ssse3(p+i,n-i,out+o);
}
static long b64_encode_whatwg(const char* in,size_t n,char** outp)
{
    unsigned char* scratch=NULL;
    const unsigned char* units=(const unsigned char*)in;
    size_t un=n;
    char* out;
    long rc;
    if (n==(size_t)-1) return ESB64_ERR_NO_MEM;
    if (!encode_ascii_only(units,n)) {
        scratch=(unsigned char*)espk_malloc(n+1);
        if (!scratch) return ESB64_ERR_NO_MEM;
        rc=encode_recover_latin1(units,n,scratch,&un);
        if (rc!=ESABI_OK) { espk_free(scratch); return rc; }
        units=scratch;
    }
    if (un>(size_t)-1-2 || ((un+2)/3)>((size_t)-1-1)/4) {
        if (scratch) espk_free(scratch);
        return ESB64_ERR_NO_MEM;
    }
    out=(char*)espk_malloc(((un+2)/3)*4+1);
    if (!out) { if (scratch) espk_free(scratch); return ESB64_ERR_NO_MEM; }
    if (un>=256 && cpu_has_avx2()) encode_avx2(units,un,out);
    else encode_ssse3(units,un,out);
    if (scratch) espk_free(scratch);
    *outp=out;
    return ESABI_OK;
}
#else
static long b64_encode_whatwg(const char* in, size_t n, char** outp)
{
    unsigned char* units;
    size_t un = 0, i, o = 0;
    char* out;
    units = (unsigned char*)espk_malloc(n + 1);
    if (units == NULL) {
        return ESB64_ERR_NO_MEM;
    }
        i = 0;
    /* word-at-a-time ASCII fast path: 8 units per iteration when the input
       word has no high bytes (the facade guarantees Latin1, so high bytes
       only appear as 2-byte UTF-8 pairs handled by the slow loop). */
    while (i + 8 <= n) {
        unsigned long long x;
        memcpy(&x, in + i, 8);
        if (x & ESPK_HIGH) {
            break;
        }
        units[un] = (unsigned char)in[i];
        units[un + 1] = (unsigned char)in[i + 1];
        units[un + 2] = (unsigned char)in[i + 2];
        units[un + 3] = (unsigned char)in[i + 3];
        units[un + 4] = (unsigned char)in[i + 4];
        units[un + 5] = (unsigned char)in[i + 5];
        units[un + 6] = (unsigned char)in[i + 6];
        units[un + 7] = (unsigned char)in[i + 7];
        un += 8;
        i += 8;
    }
    while (i < n) {
        unsigned char c = (unsigned char)in[i];
        if (c < 0x80) {
            units[un++] = c;
            i += 1;
        }
        else if ((c == 0xC2 || c == 0xC3) && i + 1 < n &&
                 (unsigned char)in[i + 1] >= 0x80 &&
                 (unsigned char)in[i + 1] <= 0xBF) {
            units[un++] = (unsigned char)(((c & 0x1F) << 6) |
                                          ((unsigned char)in[i + 1] & 0x3F));
            i += 2;
        }
        else {
            espk_free(units);
            return ESB64_ERR_B64_LATIN1; /* not Latin1 (cannot reach via facade) */
        }
    }
    out = (char*)espk_malloc(((un + 2) / 3) * 4 + 1);
    if (out == NULL) {
        espk_free(units);
        return ESB64_ERR_NO_MEM;
    }
    /* encode 4 groups (12 units) per iteration: 4 independent value chains */
    i = 0;
    while (i + 11 < un) {
        unsigned long v0 = ((unsigned long)units[i] << 16) |
                           ((unsigned long)units[i + 1] << 8) | units[i + 2];
        unsigned long v1 = ((unsigned long)units[i + 3] << 16) |
                           ((unsigned long)units[i + 4] << 8) | units[i + 5];
        unsigned long v2 = ((unsigned long)units[i + 6] << 16) |
                           ((unsigned long)units[i + 7] << 8) | units[i + 8];
        unsigned long v3 = ((unsigned long)units[i + 9] << 16) |
                           ((unsigned long)units[i + 10] << 8) | units[i + 11];
        out[o] = b64_alphabet[(v0 >> 18) & 63];
        out[o + 1] = b64_alphabet[(v0 >> 12) & 63];
        out[o + 2] = b64_alphabet[(v0 >> 6) & 63];
        out[o + 3] = b64_alphabet[v0 & 63];
        out[o + 4] = b64_alphabet[(v1 >> 18) & 63];
        out[o + 5] = b64_alphabet[(v1 >> 12) & 63];
        out[o + 6] = b64_alphabet[(v1 >> 6) & 63];
        out[o + 7] = b64_alphabet[v1 & 63];
        out[o + 8] = b64_alphabet[(v2 >> 18) & 63];
        out[o + 9] = b64_alphabet[(v2 >> 12) & 63];
        out[o + 10] = b64_alphabet[(v2 >> 6) & 63];
        out[o + 11] = b64_alphabet[v2 & 63];
        out[o + 12] = b64_alphabet[(v3 >> 18) & 63];
        out[o + 13] = b64_alphabet[(v3 >> 12) & 63];
        out[o + 14] = b64_alphabet[(v3 >> 6) & 63];
        out[o + 15] = b64_alphabet[v3 & 63];
        o += 16;
        i += 12;
    }
    while (i + 3 <= un) {
        unsigned long v = ((unsigned long)units[i] << 16) |
                          ((unsigned long)units[i + 1] << 8) | units[i + 2];
        out[o++] = b64_alphabet[(v >> 18) & 63];
        out[o++] = b64_alphabet[(v >> 12) & 63];
        out[o++] = b64_alphabet[(v >> 6) & 63];
        out[o++] = b64_alphabet[v & 63];
        i += 3;
    }
    if (un - i == 1) {
        unsigned long v = (unsigned long)units[i] << 16;
        out[o++] = b64_alphabet[(v >> 18) & 63];
        out[o++] = b64_alphabet[(v >> 12) & 63];
        out[o++] = '=';
        out[o++] = '=';
    }
    else if (un - i == 2) {
        unsigned long v = ((unsigned long)units[i] << 16) |
                          ((unsigned long)units[i + 1] << 8);
        out[o++] = b64_alphabet[(v >> 18) & 63];
        out[o++] = b64_alphabet[(v >> 12) & 63];
        out[o++] = b64_alphabet[(v >> 6) & 63];
        out[o++] = '=';
    }
    out[o] = '\0';
    espk_free(units);
    *outp = out;
    return ESABI_OK;
}
#endif

/* b64encode(s) -> base64 string (Latin1 input; else error 10002). */
ESABI_DIRECT_FUNCTION(b64encode)
{
    long rc;
    char* out = NULL;
    if (argc != 1 || argv[0].type != ESABI_TYPE_STRING) {
        return ESABI_ERR_BAD_ARGUMENTS;
    }
    rc = b64_encode_whatwg(argv[0].payload.string_value, strlen(argv[0].payload.string_value), &out);
    if (rc != ESABI_OK) {
        return rc;
    }
    esabi_value_set_string(retval, out);
    return ESABI_OK;
}

/* Direct UTF-8 transport: the host already marshals well-formed Unicode
 * as UTF-8. Avoid a second trip through Latin1 and the ES3 URI codec.
 * Undefined is a fail-open sentinel for unrepresentable or invalid text.
 * Windows strict UTF-8 validation rejects overlongs, surrogates and
 * out-of-range scalars. The existing ES3 lane owns replacement semantics.
 */
static int valid_utf8_wire(const char* s,size_t n)
{
    if (!n) return 1;
    if (n>0x7fffffffu) return 0;
    return MultiByteToWideChar(CP_UTF8,8u,s,(int)n,NULL,0)>0;
}
ESABI_DIRECT_FUNCTION(b64encodeUtf8)
{
    const char* in;
    size_t n;
    char* out;
    if (argc!=1 || argv[0].type!=ESABI_TYPE_STRING) return ESABI_ERR_BAD_ARGUMENTS;
    in=argv[0].payload.string_value;
    n=strlen(in);
    if (!valid_utf8_wire(in,n)) { esabi_value_set_undefined(retval); return ESABI_OK; }
    if (n>(size_t)-1-2 || (n+2)/3>((size_t)-1-1)/4) return ESB64_ERR_NO_MEM;
    out=(char*)espk_malloc(((n+2)/3)*4+1);
    if (!out) return ESB64_ERR_NO_MEM;
#if defined(ESPK_AVX2_DISPATCH)
    if (n>=256 && cpu_has_avx2()) encode_avx2((const unsigned char*)in,n,out);
    else encode_ssse3((const unsigned char*)in,n,out);
#else
    encode_scalar_tail((const unsigned char*)in,n,out);
#endif
    esabi_value_set_string(retval,out);
    return ESABI_OK;
}
ESABI_DIRECT_FUNCTION(b64decodeUtf8)
{
    unsigned char* raw=NULL;
    size_t n=0,high=0;
    long rc;
    if (argc!=1 || argv[0].type!=ESABI_TYPE_STRING) return ESABI_ERR_BAD_ARGUMENTS;
    rc=b64_decode_raw(argv[0].payload.string_value,strlen(argv[0].payload.string_value),&raw,&n);
    if (rc!=ESABI_OK) return rc;
    if (!count_transport(raw,n,&high) || (high && !valid_utf8_wire((const char*)raw,n))) {
        espk_free(raw);
        esabi_value_set_undefined(retval);
        return ESABI_OK;
    }
    raw[n]=0;
    esabi_value_set_string(retval,(char*)raw);
    return ESABI_OK;
}

/* ---- ESPK_TEST_MAIN: allocator stress hook ------------------------------
 * Compiles to a freestanding console main() (no exports needed; kernel32
 * supplies VirtualAlloc/VirtualFree). Uses ONLY espk_malloc/espk_free/
 * strlen/memcpy/memset and plain loops - no CRT. Returns 0 on success, or a
 * nonzero stage number (1..5) on failure.
 * Build: clang --target=x86_64-pc-windows-msvc -O2 -DESPK_TEST_MAIN
 *        -march=x86-64-v2 native/espk-b64.c -o espk-test.exe kernel32.lib
 */
#ifdef ESPK_TEST_MAIN

/* deterministic LCG (no CRT rand) */
static unsigned long g_test_rng = 0x12345678u;

static unsigned long test_rand(void)
{
    g_test_rng = g_test_rng * 1664525u + 1013904223u;
    return g_test_rng;
}

/* deterministic fill/check pattern for owner index i */
static void test_fill(unsigned char* p, size_t n, size_t i)
{
    size_t k;
    for (k = 0; k < n; k++) {
        p[k] = (unsigned char)((i * 131u + k) & 0xFFu);
    }
}

static int test_check(const unsigned char* p, size_t n, size_t i)
{
    size_t k;
    for (k = 0; k < n; k++) {
        if (p[k] != (unsigned char)((i * 131u + k) & 0xFFu)) {
            return 1;
        }
    }
    return 0;
}

/* stage 1 + 5 share the long-lived-session block table (file scope so stage
   5 can free what stage 1 deliberately keeps allocated) */
#define TEST_LIVE_N 2000
static void* g_t1_blk[TEST_LIVE_N];
static size_t g_t1_sz[TEST_LIVE_N];

/* stage 1: long-lived session - ~2000 buffers of 8-32 KiB kept allocated
   with NO frees. This crosses the 16 MiB static pool (~40 MiB total); the
   OLD fixed-pool allocator returns NULL here. Assert every allocation
   succeeds, the arena grew past the static segment, and every buffer's
   contents verify (catches overlap/aliasing). */
static int test_stage1(void)
{
    size_t i;
    for (i = 0; i < TEST_LIVE_N; i++) {
        g_t1_sz[i] = 8u * 1024u + (size_t)(test_rand() % (24u * 1024u));
        g_t1_blk[i] = espk_malloc(g_t1_sz[i]);
        if (g_t1_blk[i] == NULL) {
            return 1;
        }
        test_fill((unsigned char*)g_t1_blk[i], g_t1_sz[i], i);
    }
    for (i = 0; i < TEST_LIVE_N; i++) {
        if (test_check((const unsigned char*)g_t1_blk[i], g_t1_sz[i], i)) {
            return 1;
        }
    }
    if (espk_segment_count() <= 1 || espk_total_capacity() <= ESPK_POOL_SIZE) {
        return 1;
    }
    return 0;
}

/* stage 2: full alloc/free cycle - grow again, free everything, and assert
   every non-static segment that became empty was VirtualFree'd (segment
   count returns to its pre-stage value - stage 1's buffers are still live,
   so their segments must remain). Re-allocating after the release must
   succeed (seg0 free-list reuse). */
static int test_stage2(void)
{
    static void* blk[TEST_LIVE_N];
    static size_t sz[TEST_LIVE_N];
    size_t i;
    size_t before = espk_segment_count();
    for (i = 0; i < TEST_LIVE_N; i++) {
        sz[i] = 8u * 1024u + (size_t)(test_rand() % (24u * 1024u));
        blk[i] = espk_malloc(sz[i]);
        if (blk[i] == NULL) {
            return 1;
        }
        test_fill((unsigned char*)blk[i], sz[i], i + 4000u);
    }
    for (i = 0; i < TEST_LIVE_N; i++) {
        espk_free(blk[i]);
    }
    if (espk_segment_count() != before) {
        return 1; /* growth segments were not released */
    }
    for (i = 0; i < 128; i++) {
        void* q = espk_malloc(16u * 1024u);
        if (q == NULL) {
            return 1;
        }
        test_fill((unsigned char*)q, 16u * 1024u, i + 9000u);
        if (test_check((const unsigned char*)q, 16u * 1024u, i + 9000u)) {
            return 1;
        }
        espk_free(q);
    }
    if (espk_segment_count() != before) {
        return 1;
    }
    return 0;
}

/* stage 3: host-misuse guards - foreign pointers and double-frees are
   silent no-ops, and the allocator stays healthy afterwards. */
static int test_stage3(void)
{
    unsigned char stackbuf[64];
    void* a;
    void* b;
    size_t before = espk_segment_count();
    memset(stackbuf, 0, sizeof(stackbuf));
    a = espk_malloc(100);
    if (a == NULL) {
        return 1;
    }
    espk_free(a);
    espk_free(a); /* double free: must be a no-op */
    b = espk_malloc(100);
    if (b == NULL) {
        return 1;
    }
    test_fill((unsigned char*)b, 100, 0x11u);
    if (test_check((const unsigned char*)b, 100, 0x11u)) {
        return 1;
    }
    /* foreign pointers: stack object, bogus address, the ESInitialize
       signature literal, a pointer inside the pool that is not a valid
       block start (misaligned), and one-past-the-pool */
    espk_free(stackbuf);
    espk_free((void*)(unsigned long long)0x1234);
    espk_free((void*)"b64encode_s,b64decode_s,b64decodeToFile_ss");
    espk_free(g_pool + 4);
    espk_free(g_pool + ESPK_POOL_SIZE);
    if (espk_segment_count() != before) {
        return 1;
    }
    espk_free(b);
    return 0;
}

/* dedicated coalescing check (runs FIRST, on the pristine allocator so the
   block run is bump-contiguous in seg0): 512 x 8 KiB blocks freed odd-first
   then even-reverse must fully coalesce into ONE extent; a subsequent ~4 MiB
   allocation must be served by that coalesced run via first-fit WITHOUT
   growing a new segment (segment count stays 1 - growth would mean the
   coalesced extent was not produced). */
static int test_coalesce(void)
{
    enum { CB = 512 };
    static void* cb[CB];
    size_t total = CB * 8192u;
    size_t j;
    void* big;
    for (j = 0; j < CB; j++) {
        cb[j] = espk_malloc(8192);
        if (cb[j] == NULL) {
            return 1;
        }
    }
    for (j = 1; j < CB; j += 2) {
        espk_free(cb[j]); /* odd blocks */
    }
    /* even blocks, reverse order (coalesces each even with the adjacent
       already-free odd blocks, ending in one merged extent) */
    j = CB - 2;
    for (;;) {
        espk_free(cb[j]);
        if (j == 0) {
            break;
        }
        j -= 2;
    }
    big = espk_malloc(total - 4096);
    if (big == NULL) {
        return 1; /* coalescing did not yield the full extent */
    }
    if (espk_segment_count() != 1) {
        return 1; /* big was served by growth, not the coalesced run */
    }
    test_fill((unsigned char*)big, total - 4096, 0xABu);
    if (test_check((const unsigned char*)big, total - 4096, 0xABu)) {
        return 1;
    }
    espk_free(big);
    return 0;
}

/* stage 4: mixed alloc/free interleaving across many size classes, random
   sizes and random free order (stresses free-list reuse, address-ordered
   insertion and same-segment coalescing). */
static int test_stage4(void)
{
    static const size_t classes[] = {
        0, 1, 2, 3, 7, 8, 9, 15, 16, 17, 31, 32, 33, 63, 64, 65, 127, 128,
        129, 255, 256, 257, 511, 1023, 1024, 4095, 4096, 8192, 16384, 32768,
        65535, 65536, 65537, 131072, 262144, 1048576
    };
    enum { MAX_SLOTS = 256 };
    static void* slots[MAX_SLOTS];
    static size_t slot_n[MAX_SLOTS];
    static size_t slot_i[MAX_SLOTS];
    unsigned long round;
    size_t live = 0;
    size_t k;
    for (k = 0; k < MAX_SLOTS; k++) {
        slots[k] = NULL;
    }
    for (round = 0; round < 4000; round++) {
        if (live == 0 || (test_rand() & 1u) != 0) {
            for (k = 0; k < MAX_SLOTS; k++) {
                if (slots[k] == NULL) {
                    break;
                }
            }
            if (k < MAX_SLOTS) {
                size_t cls = (size_t)(test_rand() %
                                      (sizeof(classes) / sizeof(classes[0])));
                size_t n = classes[cls];
                void* p = espk_malloc(n);
                if (p == NULL) {
                    return 1;
                }
                slots[k] = p;
                slot_n[k] = n;
                slot_i[k] = 1000u + (size_t)round;
                if (n > 0) {
                    test_fill((unsigned char*)p, n, slot_i[k]);
                }
                live++;
            }
        }
        else {
            size_t pick = (size_t)(test_rand() % MAX_SLOTS);
            if (slots[pick] != NULL) {
                espk_free(slots[pick]);
                slots[pick] = NULL;
                live--;
            }
        }
        if ((round & 63u) == 0) {
            for (k = 0; k < MAX_SLOTS; k++) {
                if (slots[k] != NULL && slot_n[k] > 0 &&
                    test_check((const unsigned char*)slots[k], slot_n[k],
                               slot_i[k])) {
                    return 1;
                }
            }
        }
    }
    for (k = 0; k < MAX_SLOTS; k++) {
        if (slots[k] != NULL) {
            espk_free(slots[k]);
            slots[k] = NULL;
        }
    }
    return 0;
}

/* stage 5: free stage 1's still-live buffers; every non-static segment must
   now be released (only seg0 remains) and the allocator must keep working. */
static int test_stage5(void)
{
    size_t i;
    for (i = 0; i < TEST_LIVE_N; i++) {
        espk_free(g_t1_blk[i]);
    }
    if (espk_segment_count() != 1) {
        return 1;
    }
    for (i = 0; i < 64; i++) {
        void* q = espk_malloc(32u * 1024u);
        if (q == NULL) {
            return 1;
        }
        test_fill((unsigned char*)q, 32u * 1024u, i + 0x55u);
        if (test_check((const unsigned char*)q, 32u * 1024u, i + 0x55u)) {
            return 1;
        }
        espk_free(q);
    }
    if (espk_segment_count() != 1) {
        return 1;
    }
    return 0;
}

int main(void)
{
    int rc;
    rc = test_coalesce();
    if (rc != 0) {
        return 1;
    }
    rc = test_stage1();
    if (rc != 0) {
        return 2;
    }
    rc = test_stage2();
    if (rc != 0) {
        return 3;
    }
    rc = test_stage3();
    if (rc != 0) {
        return 4;
    }
    rc = test_stage4();
    if (rc != 0) {
        return 5;
    }
    rc = test_stage5();
    if (rc != 0) {
        return 6;
    }
    return 0;
}

#endif /* ESPK_TEST_MAIN */
