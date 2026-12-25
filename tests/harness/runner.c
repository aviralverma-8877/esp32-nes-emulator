/* Host runner for the emulator core. Driven by harness.py; one ROM per process.
 *
 * runner run    ROM OUT frames period [pre=ROM] [fill=N] [dump=FRAME] [noreset]
 * runner bench  ROM OUT warmup frames period
 * runner life   OUT cycles ROM...
 * runner oom    ROM OUT
 *
 * OUT.txt gets "key value" lines, OUT.bin the per-frame records.
 */
#define _WIN32_WINNT 0x0600
#define HOSTALLOC_IMPL
#include <windows.h>
#include "hostalloc.h"
#include "nes/nes.h"

uint16_t *start_nes(const void *, size_t);
void run_frame(uint8_t, bool);

static FILE *txt;
static int frame_no = -1;
static const char *phase = "start";

/* ---- allocator: every block ends at an inaccessible page ---- */
#define MAXBLK 8192
static struct { uint8_t *base, *p; size_t n; bool live; } blk[MAXBLK];
static int nblk, live_blocks, alloc_count, fail_at = -1, bad_free;
static size_t live_bytes, peak_bytes;
static int fill = 0;

void *h_malloc(size_t n) {
    if (fail_at >= 0 && alloc_count++ == fail_at) return NULL;
    if (fail_at < 0) alloc_count++;
    size_t pages = (n + 3 + 4095) / 4096;
    uint8_t *b = VirtualAlloc(NULL, (pages + 1) * 4096, MEM_RESERVE, PAGE_NOACCESS);
    if (!b || !VirtualAlloc(b, pages * 4096, MEM_COMMIT, PAGE_READWRITE) || nblk == MAXBLK) {
        fprintf(txt, "harness_error allocator exhausted\n"); fflush(txt); ExitProcess(90);
    }
    uint8_t *p = b + pages * 4096 - ((n + 3) & ~3u);
    memset(p, fill, n);
    blk[nblk].base = b; blk[nblk].p = p; blk[nblk].n = n; blk[nblk++].live = true;
    live_blocks++; live_bytes += n;
    if (live_bytes > peak_bytes) peak_bytes = live_bytes;
    return p;
}
void *h_calloc(size_t n, size_t m) { void *p = h_malloc(n * m); if (p) memset(p, 0, n * m); return p; }
char *h_strdup(const char *s) { char *p = h_malloc(strlen(s) + 1); if (p) strcpy(p, s); return p; }
void h_free(void *p) {
    if (!p) return;
    for (int i = nblk - 1; i >= 0; i--) if (blk[i].p == p) {
        if (!blk[i].live) break;
        blk[i].live = false; live_blocks--; live_bytes -= blk[i].n;
        VirtualFree(blk[i].base, 0, MEM_DECOMMIT); /* stays reserved: use after free faults */
        return;
    }
    bad_free++;
    fprintf(txt, "bad_free %p phase %s caller %p\n", p, phase, __builtin_return_address(0)); fflush(txt);
}
void *h_realloc(void *p, size_t n) {
    void *q = h_malloc(n);
    if (p && q) {
        for (int i = 0; i < nblk; i++) if (blk[i].p == p && blk[i].live) memcpy(q, p, blk[i].n < n ? blk[i].n : n);
        h_free(p);
    }
    return q;
}

/* ---- ROM image: read-only like mapped flash, ending at an inaccessible page ---- */
static uint8_t *img, *img_base; static size_t img_len;
static uint8_t *img_lo, *img_hi;
#define MAXSITE 16
static struct { uint32_t eip; uint32_t n; uint32_t off; int frame; } site[MAXSITE];
static int nsite; static uint32_t rom_writes;
static uint8_t saved[16]; static uint8_t *saved_at; static size_t saved_n;

static uint8_t *load(const char *name, size_t *len) {
    FILE *f = fopen(name, "rb");
    if (!f) { fprintf(txt, "harness_error open %s\n", name); fflush(txt); ExitProcess(91); }
    fseek(f, 0, SEEK_END); size_t n = ftell(f); fseek(f, 0, SEEK_SET);
    size_t pages = n / 4096 + 1;
    /* 1 MiB of inaccessible space on both sides makes wild reads fault every time. */
    uint8_t *b = VirtualAlloc(NULL, pages * 4096 + 0x200000, MEM_RESERVE, PAGE_NOACCESS);
    if (!b) { fprintf(txt, "harness_error address space\n"); fflush(txt); ExitProcess(93); }
    img_base = b; b += 0x100000;
    VirtualAlloc(b, pages * 4096, MEM_COMMIT, PAGE_READWRITE);
    uint8_t *p = b + pages * 4096 - n;
    if (n && fread(p, 1, n, f) != n) ExitProcess(92);
    fclose(f);
    DWORD old; VirtualProtect(b, pages * 4096, PAGE_READONLY, &old);
    img = p; img_len = n; img_lo = b; img_hi = b + pages * 4096;
    *len = n;
    return p;
}

static LONG CALLBACK fault(EXCEPTION_POINTERS *e) {
    EXCEPTION_RECORD *r = e->ExceptionRecord; CONTEXT *c = e->ContextRecord; DWORD old;
    if (r->ExceptionCode == EXCEPTION_SINGLE_STEP && saved_at) {
        memcpy(saved_at, saved, saved_n); saved_at = NULL;
        VirtualProtect(img_lo, img_hi - img_lo, PAGE_READONLY, &old);
        return EXCEPTION_CONTINUE_EXECUTION;
    }
    if (r->ExceptionCode == EXCEPTION_ACCESS_VIOLATION) {
        uint8_t *a = (uint8_t *)r->ExceptionInformation[1];
        if (r->ExceptionInformation[0] == 1 && a >= img_lo && a < img_hi) {
            /* Log the write, let it run, then undo it. On the ESP32 this would be a panic. */
            int i; for (i = 0; i < nsite && site[i].eip != c->Eip; i++);
            if (i == nsite && nsite < MAXSITE) { site[i].eip = c->Eip; site[i].off = a - img; site[i].frame = frame_no; nsite++; }
            if (i < MAXSITE) site[i].n++;
            rom_writes++;
            saved_at = a; saved_n = img_hi - a < 16 ? img_hi - a : 16;
            memcpy(saved, a, saved_n);
            VirtualProtect(img_lo, img_hi - img_lo, PAGE_READWRITE, &old);
            c->EFlags |= 0x100;
            return EXCEPTION_CONTINUE_EXECUTION;
        }
        fprintf(txt, "crash %s %p rom_offset %ld eip %08x frame %d phase %s\n",
            r->ExceptionInformation[0] ? "write" : "read", a,
            a >= img_lo - 0x100000 && a < img_hi + 0x100000 ? (long)(a - img) : -1L, (unsigned)c->Eip, frame_no, phase);
    } else if (r->ExceptionCode >= 0xC0000000u) {
        fprintf(txt, "crash code %08x eip %08x frame %d phase %s\n", (unsigned)r->ExceptionCode, (unsigned)c->Eip, frame_no, phase);
    } else return EXCEPTION_CONTINUE_SEARCH;
    /* Return addresses still on the stack give the emulator callers of a library fault. */
    extern char __executable_start__ __asm__("__image_base__"), etext __asm__("_etext");
    uint32_t *sp = (uint32_t *)c->Esp; int found = 0;
    fprintf(txt, "crash_stack");
    for (int i = 0; i < 400 && found < 4 && !IsBadReadPtr(sp + i, 4); i++)
        if (sp[i] > (uint32_t)&__executable_start__ + 0x1000 && sp[i] < (uint32_t)&etext && ((uint8_t *)sp[i])[-5] == 0xE8) { fprintf(txt, " %08x", (unsigned)sp[i] - 1); found++; }
    fputc('\n', txt);
    fflush(txt); ExitProcess(99);
}
static void aborted(void) { fprintf(txt, "crash abort eip 0 frame %d phase %s\n", frame_no, phase); fflush(txt); ExitProcess(98); }
#include <signal.h>
static void on_abort(int s) { aborted(); }

/* ---- frame capture ---- */
static uint16_t *palette;
static uint32_t rowhash[240]; static int rows, row_errors; static bool benching;
static uint8_t shot[240][256]; static bool want_shot;
static inline uint32_t mix(uint32_t h, uint32_t v) { h ^= v; h *= 0x01000193u; return h ^ (h >> 15); }
static uint32_t hash(uint32_t h, const void *p, size_t n) {
    const uint8_t *b = p; uint32_t v;
    for (; n >= 4; n -= 4, b += 4) { memcpy(&v, b, 4); h = mix(h, v); }
    while (n--) h = mix(h, *b++);
    return h;
}
void output_row(int y, uint8_t *src) {
    rows++;
    if (benching) return;
    if (y < 0 || y >= 240 || (y != (rows - 1) % 240)) row_errors++;
    if (y < 0 || y >= 240) return;
    /* Hash displayed colours, so buffer flag bits may change freely. */
    uint32_t h = 2166136261u;
    for (int x = 0; x < 256; x += 2) h = mix(h, palette[src[x]] | (uint32_t)palette[src[x + 1]] << 16);
    rowhash[y] = h;
    if (want_shot) memcpy(shot[y], src, 256);
}

static uint8_t *cart_ram(void) { return mem_getpage(0x6000 >> MEM_PAGESHIFT); }

static uint32_t ram_hash(void) { return hash(1, nes_getptr()->mem->ram, 0x800); }
static uint32_t state_hash(void) {
    nes_t *n = nes_getptr(); uint32_t h = 1;
    uint32_t regs[8] = { n->cpu->pc_reg, n->cpu->a_reg, n->cpu->x_reg, n->cpu->y_reg, n->cpu->s_reg,
                         n->ppu->vaddr, n->ppu->ctrl0 | n->ppu->ctrl1 << 8, n->cycles };
    h = hash(h, regs, sizeof regs);
    h = hash(h, n->ppu->nametab, 0x1000);
    h = hash(h, n->ppu->oam, 256);
    for (int i = 0; i < 32; i++) h = mix(h, n->ppu->palette[i] & 0x3F);
    if (n->cart->prg_ram) h = hash(h, n->cart->prg_ram, n->cart->prg_ram_banks * 0x2000);
    if (n->cart->chr_ram) h = hash(h, n->cart->chr_ram, n->cart->chr_ram_banks * 0x2000);
    return h;
}
static uint8_t pad_script(int f) {
    static const uint8_t keys[] = { 8, 0, 1, 0, 128, 129, 0, 32, 2, 0, 16, 64, 0, 4, 0, 1 };
    return f < 90 ? 0 : keys[(f - 90) / 12 % 16];
}
static bool begin(const char *rom) {
    size_t n; phase = "load";
    const uint8_t *p = load(rom, &n);
    phase = "start_nes";
    palette = start_nes(p, n);
    return palette != NULL;
}
static void end(void) { phase = "shutdown"; nes_shutdown(); h_free(palette); palette = NULL; frame_no = -1; }

static void put_text(void) {
    nes_t *n = nes_getptr();
    uint8_t *w = cart_ram();
    if (w && w[1] == 0xDE && w[2] == 0xB0 && w[3] == 0x61) {
        fprintf(txt, "blargg %d ", w[0]);
        for (int i = 4; i < 0x7FF && w[i]; i++) fputc(w[i] >= 32 && w[i] < 127 ? w[i] : ' ', txt);
        fputc('\n', txt);
    }
    for (int t = 0; t < 2; t++) {
        fprintf(txt, "screen%d ", t); int gap = 1;
        for (int i = 0; i < 960; i++) {
            uint8_t c = n->ppu->nametab[t * 0x400 + i];
            if (i % 32 == 0) c = ' ' , gap = gap;
            c = n->ppu->nametab[t * 0x400 + i];
            if (c > 32 && c < 127) { fputc(c, txt); gap = 0; } else if (!gap) { fputc(' ', txt); gap = 1; }
        }
        fputc('\n', txt);
    }
    fprintf(txt, "zp0 %02x%02x%02x%02x f8 %02x\n", n->mem->ram[0], n->mem->ram[1], n->mem->ram[2], n->mem->ram[3], n->mem->ram[0xF8]);
}

static int cmd_run(int argc, char **argv) {
    const char *rom = argv[2], *pre = NULL; int frames = atoi(argv[4]), period = atoi(argv[5]), dump = -1;
    bool noreset = false;
    for (int i = 6; i < argc; i++) {
        if (!strncmp(argv[i], "pre=", 4)) pre = argv[i] + 4;
        if (!strncmp(argv[i], "fill=", 5)) fill = atoi(argv[i] + 5);
        if (!strncmp(argv[i], "dump=", 5)) dump = atoi(argv[i] + 5);
        if (!strcmp(argv[i], "noreset")) noreset = true;
    }
    char name[1024]; snprintf(name, sizeof name, "%s.bin", argv[3]);
    FILE *bin = fopen(name, "wb");
    if (pre) {
        if (begin(pre)) for (frame_no = 0; frame_no < 60; frame_no++) run_frame(pad_script(frame_no + 90), frame_no % period == 0), rows = 0;
        if (palette) end();
        nsite = 0; rom_writes = 0; row_errors = 0;
    }
    if (!begin(rom)) { fprintf(txt, "rejected 1\nleak_blocks %d\nbad_frees %d\n", live_blocks, bad_free); return 0; }
    phase = "run";
    nes_t *n = nes_getptr();
    uint8_t *vid = n->vidbuf;
    int stop = -1, reset_at = -1, resets = 0, cap = frames, limit = 3600, blank_after_reset = 0; bool fresh = true;
    for (int i = 6; i < argc; i++) if (!strncmp(argv[i], "limit=", 6)) limit = atoi(argv[i] + 6);
    if (cap > limit) cap = limit;
    for (frame_no = 0; frame_no < cap; frame_no++) {
        bool draw = frame_no % period == 0;
        rows = 0; want_shot = frame_no == dump; memset(rowhash, 0, sizeof rowhash);
        run_frame(pad_script(frame_no), draw);
        /* The frame after a reset starts at line 241, so it has no picture. */
        if (rows != (draw ? 240 : 0) && !(fresh && rows == 0)) row_errors++;
        if (fresh) blank_after_reset += draw && !rows;
        fresh = false;
        uint32_t rec[3] = { draw ? hash(1, rowhash, sizeof rowhash) : 0, ram_hash(), state_hash() };
        fwrite(rec, sizeof rec, 1, bin);
        uint8_t *w = cart_ram();
        if (w && w[1] == 0xDE && w[2] == 0xB0 && w[3] == 0x61 && !noreset) {
            if (stop < 0) cap = limit;
            if (w[0] < 0x80 && stop < 0) { stop = frame_no; cap = frame_no + 20; }
            if (w[0] == 0x81 && reset_at < 0 && resets < 4) reset_at = frame_no + 12;
        }
        if (reset_at == frame_no) { nes_reset(false); nes_setvidbuf(vid); resets++; reset_at = -1; fresh = true; }
        if (frame_no == dump) {
            snprintf(name, sizeof name, "%s.dump", argv[3]);
            FILE *d = fopen(name, "wb");
            for (int y = 0; y < 240; y++) for (int x = 0; x < 256; x++) fwrite(&palette[shot[y][x]], 2, 1, d);
            fwrite(n->mem->ram, 1, 0x800, d); fwrite(n->ppu->nametab, 1, 0x1000, d); fwrite(n->ppu->oam, 1, 256, d);
            fclose(d); break;
        }
    }
    fclose(bin);
    fprintf(txt, "frames %d\nresets %d\nrow_errors %d\njammed %d\n", frame_no, resets, row_errors, n->cpu->jammed);
    put_text();
    fprintf(txt, "rom_writes %u\n", (unsigned)rom_writes);
    for (int i = 0; i < nsite; i++) fprintf(txt, "rom_write_site %08x count %u offset %u frame %d\n", (unsigned)site[i].eip, (unsigned)site[i].n, (unsigned)site[i].off, site[i].frame);
    end();
    fprintf(txt, "leak_blocks %d\nbad_frees %d\npeak_heap %u\n", live_blocks, bad_free, (unsigned)peak_bytes);
    return 0;
}

static int cmd_bench(char **argv) {
    int warm = atoi(argv[4]), frames = atoi(argv[5]), period = atoi(argv[6]);
    if (!begin(argv[2])) { fprintf(txt, "rejected 1\n"); return 0; }
    phase = "bench"; benching = true;
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);
    uint32_t *out = malloc(frames * 8);
    LARGE_INTEGER hz, a, b; QueryPerformanceFrequency(&hz);
    for (int f = 0; f < warm + frames; f++) {
        ULONG64 c0, c1; frame_no = f;
        QueryPerformanceCounter(&a); QueryThreadCycleTime(GetCurrentThread(), &c0);
        run_frame(pad_script(f), f % period == 0);
        QueryThreadCycleTime(GetCurrentThread(), &c1); QueryPerformanceCounter(&b);
        if (f >= warm) { out[(f - warm) * 2] = c1 - c0; out[(f - warm) * 2 + 1] = (b.QuadPart - a.QuadPart) * 1000000000ll / hz.QuadPart; }
    }
    char name[1024]; snprintf(name, sizeof name, "%s.bin", argv[3]);
    FILE *bin = fopen(name, "wb"); fwrite(out, 8, frames, bin); fclose(bin);
    fprintf(txt, "rom_writes %u\n", (unsigned)rom_writes);
    end(); return 0;
}

static int cmd_life(int argc, char **argv) {
    int cycles = atoi(argv[3]); int base = 0;
    for (int i = 0; i < cycles; i++) {
        if (begin(argv[4 + i % (argc - 4)])) {
            phase = "run";
            for (frame_no = 0; frame_no < 3; frame_no++) run_frame(0, frame_no == 0);
            end();
        }
        VirtualFree(img_base, 0, MEM_RELEASE); img_lo = img_hi = NULL;
        if (live_blocks != base) { fprintf(txt, "leak after cycle %d: %d blocks %u bytes\n", i, live_blocks, (unsigned)live_bytes); base = live_blocks; }
    }
    phase = "second shutdown"; nes_shutdown();
    fprintf(txt, "cycles %d\nleak_blocks %d\nbad_frees %d\n", cycles, live_blocks, bad_free);
    return 0;
}

static int cmd_oom(char **argv) {
    size_t n; const uint8_t *p = load(argv[2], &n);
    phase = "oom";
    for (int i = 0; i < 64; i++) {
        fail_at = i; alloc_count = 0; frame_no = i;
        palette = start_nes(p, n);
        bool injected = alloc_count > i;
        if (palette) {
            if (injected) { fprintf(txt, "oom_continued allocation %d\n", i); fflush(txt); run_frame(0, true); run_frame(1, true); }
            end();
        }
        if (live_blocks) { fprintf(txt, "oom_leak allocation %d blocks %d\n", i, live_blocks); for (int k = 0; k < nblk; k++) if (blk[k].live) h_free(blk[k].p); }
        if (!injected) { fprintf(txt, "oom_points %d\n", i); break; }
    }
    fprintf(txt, "bad_frees %d\n", bad_free);
    return 0;
}

int main(int argc, char **argv) {
    if (argc < 4) return 2;
    char name[1024]; snprintf(name, sizeof name, "%s.txt", argv[!strcmp(argv[1], "life") ? 2 : 3]);
    txt = fopen(name, "w"); if (!txt) return 2;
    SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX);
    signal(SIGABRT, on_abort);
    AddVectoredExceptionHandler(1, fault);
    int r = 2;
    if (!strcmp(argv[1], "run")) r = cmd_run(argc, argv);
    if (!strcmp(argv[1], "bench")) r = cmd_bench(argv);
    if (!strcmp(argv[1], "life")) r = cmd_life(argc, argv);
    if (!strcmp(argv[1], "oom")) r = cmd_oom(argv);
    fprintf(txt, "done 1\n"); fclose(txt);
    return r;
}
