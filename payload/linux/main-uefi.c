/*
 * main-uefi.c — ps4-uefi boot payload (fork of ps4-linux-loader main-aio.c @9acef9f)
 *
 * Same kernel exploit path, firmware table and kexec blobs as the AIO Linux
 * payload, but it boots the ps4-uefi loader (phase4 + Universal Payload)
 * instead of a Linux bzImage:
 *   - image: phase4 payload.bin (flat, entry at +0x200) or phase4 bzImage,
 *     read from ps4-uefi/phase4.bin|bzImage on USB / HDD, else the copy
 *     embedded at build time;
 *   - no initramfs: the kexec blob still prepends its firmware cpio
 *     (GPU firmware, EDID, HDD EAP key), which is all phase4 reads;
 *   - no bootargs.txt: the command line is generated ("ps4.vram=<MiB>");
 *   - VRAM carve-out from vram.txt (decimal MiB, power of two 256..4096),
 *     default 256; the kexec blob is built with -DPS4UEFI (no own IVRS).
 */

#include <sys/types.h>
#include <stddef.h>
#include <unistd.h>
#include <sys/fcntl.h>
#include <sys/mman.h>
#include <signal.h>
#include <sys/thr.h>
#include <time.h>
#include <sys/sysctl.h>
#include "sb_detect.h"


#include "aio_types.h"
#include "fw_detect.h"
#include "fw_offsets.h"

void* dlopen(const char*, int);
void* dlsym(void*, const char*);

typedef int (*t_sysctlbyname)(const char *, void *, size_t *, const void *, size_t);
void thr_exit(long *state);

static unsigned long long str_len(const char *s)
{
    unsigned long long len = 0;

    while (s && s[len])
        len++;

    return len;
}

static void log_msg(const char *msg)
{
    unsigned long long len = str_len(msg);

    if (len)
        write(1, msg, len);
    if (!len || msg[len - 1] != '\n')
        write(1, "\n", 1);
}

// Universal kexec blobs
asm("kexec_505:\n.incbin \"kexec-build-uefi/505/kexec.bin\"\nkexec_505_end:\n");
asm("kexec_672:\n.incbin \"kexec-build-uefi/672/kexec.bin\"\nkexec_672_end:\n");
asm("kexec_700:\n.incbin \"kexec-build-uefi/700/kexec.bin\"\nkexec_700_end:\n");
asm("kexec_750:\n.incbin \"kexec-build-uefi/750/kexec.bin\"\nkexec_750_end:\n");
asm("kexec_800:\n.incbin \"kexec-build-uefi/800/kexec.bin\"\nkexec_800_end:\n");
asm("kexec_850:\n.incbin \"kexec-build-uefi/850/kexec.bin\"\nkexec_850_end:\n");
asm("kexec_900:\n.incbin \"kexec-build-uefi/900/kexec.bin\"\nkexec_900_end:\n");
asm("kexec_903:\n.incbin \"kexec-build-uefi/903/kexec.bin\"\nkexec_903_end:\n");
asm("kexec_960:\n.incbin \"kexec-build-uefi/960/kexec.bin\"\nkexec_960_end:\n");
asm("kexec_1000:\n.incbin \"kexec-build-uefi/1000/kexec.bin\"\nkexec_1000_end:\n");
asm("kexec_1050:\n.incbin \"kexec-build-uefi/1050/kexec.bin\"\nkexec_1050_end:\n");
asm("kexec_1100:\n.incbin \"kexec-build-uefi/1100/kexec.bin\"\nkexec_1100_end:\n");
asm("kexec_1102:\n.incbin \"kexec-build-uefi/1102/kexec.bin\"\nkexec_1102_end:\n");
asm("kexec_1150:\n.incbin \"kexec-build-uefi/1150/kexec.bin\"\nkexec_1150_end:\n");
asm("kexec_1200:\n.incbin \"kexec-build-uefi/1200/kexec.bin\"\nkexec_1200_end:\n");
asm("kexec_1250:\n.incbin \"kexec-build-uefi/1250/kexec.bin\"\nkexec_1250_end:\n");
asm("kexec_1300:\n.incbin \"kexec-build-uefi/1300/kexec.bin\"\nkexec_1300_end:\n");
asm("kexec_1302:\n.incbin \"kexec-build-uefi/1302/kexec.bin\"\nkexec_1302_end:\n");
asm("kexec_1350:\n.incbin \"kexec-build-uefi/1350/kexec.bin\"\nkexec_1350_end:\n");
asm("kexec_1352:\n.incbin \"kexec-build-uefi/1352/kexec.bin\"\nkexec_1352_end:\n");
asm("kexec_1400:\n.incbin \"kexec-build-uefi/1400/kexec.bin\"\nkexec_1400_end:\n");
asm("kexec_1402:\n.incbin \"kexec-build-uefi/1402/kexec.bin\"\nkexec_1402_end:\n");
asm("kexec_1404:\n.incbin \"kexec-build-uefi/1404/kexec.bin\"\nkexec_1404_end:\n");

/* Forward declarations for all blob symbols */
extern char kexec_505[], kexec_505_end[];
extern char kexec_672[], kexec_672_end[];
extern char kexec_700[], kexec_700_end[];
extern char kexec_750[], kexec_750_end[];
extern char kexec_800[], kexec_800_end[];
extern char kexec_850[], kexec_850_end[];
extern char kexec_900[], kexec_900_end[];
extern char kexec_903[], kexec_903_end[];
extern char kexec_960[], kexec_960_end[];
extern char kexec_1000[], kexec_1000_end[];
extern char kexec_1050[], kexec_1050_end[];
extern char kexec_1100[], kexec_1100_end[];
extern char kexec_1102[], kexec_1102_end[];
extern char kexec_1150[], kexec_1150_end[];
extern char kexec_1200[], kexec_1200_end[];
extern char kexec_1250[], kexec_1250_end[];
extern char kexec_1300[], kexec_1300_end[];
extern char kexec_1302[], kexec_1302_end[];
extern char kexec_1350[], kexec_1350_end[];
extern char kexec_1352[], kexec_1352_end[];
extern char kexec_1400[], kexec_1400_end[];
extern char kexec_1402[], kexec_1402_end[];
extern char kexec_1404[], kexec_1404_end[];

// Globals set by main() and used by kernel_main()
// kernel_main() runs in kernel context but can still read
// payload globals because the payload's physical memory remains mapped.

static fw_offsets_t *g_fw       = (fw_offsets_t *)0;
static char         *g_kexec_s  = (char *)0;
static char         *g_kexec_e  = (char *)0;


// Helper functions

static fw_offsets_t *find_offsets_by_fw(u16 fw)
{
    u16 norm = normalize_fw_ver(fw);
    for (int i = 0; fw_table[i].fw_ver != 0; i++) {
        if (fw_table[i].fw_ver == norm)
            return &fw_table[i];
    }
    return (fw_offsets_t *)0;
}

/*
 * get_kexec_blob — returns the start/end of the embedded kexec
 * binary according to the normalized firmware version. Switch,
 * to avoid problems with linkers and addresses.
 */
static void get_kexec_blob(u16 norm_fw, char **start, char **end)
{
    switch (norm_fw) {
    case  505: *start = kexec_505;  *end = kexec_505_end;  break;
    case  672: *start = kexec_672;  *end = kexec_672_end;  break;
    case  700: *start = kexec_700;  *end = kexec_700_end;  break;
    case  750: *start = kexec_750;  *end = kexec_750_end;  break;
    case  800: *start = kexec_800;  *end = kexec_800_end;  break;
    case  850: *start = kexec_850;  *end = kexec_850_end;  break;
    case  900: *start = kexec_900;  *end = kexec_900_end;  break;
    case  903: *start = kexec_903;  *end = kexec_903_end;  break;
    case  960: *start = kexec_960;  *end = kexec_960_end;  break;
    case 1000: *start = kexec_1000; *end = kexec_1000_end; break;
    case 1050: *start = kexec_1050; *end = kexec_1050_end; break;
    case 1100: *start = kexec_1100; *end = kexec_1100_end; break;
    case 1102: *start = kexec_1102; *end = kexec_1102_end; break;
    case 1150: *start = kexec_1150; *end = kexec_1150_end; break;
    case 1200: *start = kexec_1200; *end = kexec_1200_end; break;
    case 1250: *start = kexec_1250; *end = kexec_1250_end; break;
    case 1300: *start = kexec_1300; *end = kexec_1300_end; break;
    case 1302: *start = kexec_1302; *end = kexec_1302_end; break;
    case 1350: *start = kexec_1350; *end = kexec_1350_end; break;
    case 1352: *start = kexec_1352; *end = kexec_1352_end; break;
    case 1400: *start = kexec_1400; *end = kexec_1400_end; break;
    case 1402: *start = kexec_1402; *end = kexec_1402_end; break;
    case 1404: *start = kexec_1404; *end = kexec_1404_end; break;
    default:   *start = (char *)0;  *end = (char *)0;      break;
    }
}

// Platform-specific helper functions for AIO launch

asm("kexec_load:\nmov %rcx, %r10\nmov $153, %rax\nsyscall\nret");

int kexec_load(char *kernel, unsigned long long kernel_size,
               char *initrd,  unsigned long long initrd_size,
               char *cmdline, int vram_mb);

int read_file(char *path, char **ptr, unsigned long long *sz)
{
    int fd = open(path, O_RDONLY);
    if (fd < 0) return -1;
    *sz = lseek(fd, 0, SEEK_END);
    *ptr = mmap(NULL, *sz, PROT_READ | PROT_WRITE,
                MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    char *p = *ptr;
    unsigned long long l = *sz;
    lseek(fd, 0, SEEK_SET);
    while (l) {
        unsigned long long chk = read(fd, p, l);
        if (chk <= 0) return -1;
        p += chk;
        l -= chk;
    }
    close(fd);
    return 0;
}

// evf_open, evf_cancel, evf_close - some events for reboot
int evf_open(char *);
void evf_cancel(int, unsigned long long, unsigned long long);
void evf_close(int);

void reboot_thread(void *_)
{
    // Wait a bit and then reboot
    nanosleep((const struct timespec *)
              "\1\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0", NULL);
    int evf = evf_open("SceSysCoreReboot");
    evf_cancel(evf, 0x4000, 0);
    evf_close(evf);
    kill(1, SIGUSR1);
    
    // Threads must not return, so we exit or hang.
    // A return would cause user thread fatal error
    thr_exit(NULL);
    for(;;);
}

void alert(const char* msg)
{
    static int(*sceSysUtilSendSystemNotificationWithText)(int, const char*);
    if(!sceSysUtilSendSystemNotificationWithText)
    {
        // Try standard path first, then common path
        void* handle = dlopen("/system/common/lib/libSceSysUtil.sprx", 0);
        if(!handle) handle = dlopen("libSceSysUtil.sprx", 0);
        
        if(handle)
            sceSysUtilSendSystemNotificationWithText = dlsym(handle, "sceSysUtilSendSystemNotificationWithText");
    }
    
    if(sceSysUtilSendSystemNotificationWithText)
        sceSysUtilSendSystemNotificationWithText(222, msg);
}

int my_atoi(const char *s)
{
    int ret = 0, neg = 0;
    while (*s == ' ') s++;
    neg = (*s == '-') ? 1 : 0;
    for (; *s; s++) {
        char c = *s;
        if ('0' <= c && c <= '9') { ret *= 10; ret += c - '0'; }
        else break;
    }
    return neg ? -ret : ret;
}

static int pack_kexec_args(int vram_mb, u16 fw_ver, int sb_val)
{
    u32 sb_family = (u32)((sb_val >> 16) & 0xF); 
    
    return (int)(
        ((sb_family & 0xF) << KEXEC_SB_SHIFT) | 
        ((u32)fw_ver << KEXEC_FW_SHIFT)       | 
        ((u32)vram_mb & KEXEC_VRAM_MASK)
    );
}

// kernel_main() — in kernel context after kexec exploit
// Reads g_fw / g_kexec_s / g_kexec_e which main() sets

void kexec(void *f, void *u);

static unsigned long long get_syscall(void)
{
    unsigned int eax, ecx, edx;
    ecx = 0xc0000082;
    asm volatile("rdmsr" : "=a"(eax), "=d"(edx) : "c"(ecx));
    return ((unsigned long long)edx) << 32 | eax;
}

void kernel_main(void)
{
    // kernel_base calculate
    unsigned long long kernel_base = get_syscall() - g_fw->xfast_syscall;

    // Disable write-protect to patch kernel
    asm volatile("cli\nmov %%cr0, %%rax\nbtc $16, %%rax\nmov %%rax, %%cr0"
                 : : : "rax");

    *(char *)(kernel_base + g_fw->patch1) = 0x07;
    *(char *)(kernel_base + g_fw->patch2) = 0x07;
    // pstate set before shutdown (needed for PS4 Pro)
    *(char *)(kernel_base + g_fw->pstate)  = 0x03;

    asm volatile("mov %%cr0, %%rax\nbts $16, %%rax\nmov %%rax, %%cr0\nsti"
                 : : : "rax");

    unsigned long long early_printf = kernel_base + g_fw->printf_off;
    unsigned long long kmem_alloc   = kernel_base + g_fw->kmem_alloc;
    unsigned long long kernel_map   = kernel_base + g_fw->kernel_map;

    // Kernel memory alloc and copy kexec blob
    char *new_kexec = ((char *(*)(unsigned long long, unsigned long long))
                       kmem_alloc)(*(unsigned long long *)kernel_map,
                                   g_kexec_e - g_kexec_s);
    for (int i = 0; g_kexec_s + i != g_kexec_e; i++)
        new_kexec[i] = g_kexec_s[i];

    // Launch kexec blob
    ((void (*)(void *, void *))new_kexec)((void *)early_printf, NULL);
}


int get_sb_id() {
    static t_sysctlbyname p_sysctlbyname = NULL;

    if (!p_sysctlbyname) {
        // Resolve it from libkernel.sprx which is always loaded
        void* handle = dlopen("libkernel.sprx", 0); 
        if (!handle) handle = dlopen("/system/common/lib/libkernel.sprx", 0);
        
        p_sysctlbyname = (t_sysctlbyname)dlsym(handle, "sysctlbyname");
    }

    if (p_sysctlbyname) {
        uint32_t id = 0;
        size_t len = sizeof(id);
        // Call the resolved function pointer
        if (p_sysctlbyname("hw.sce_subsys_subid", &id, &len, NULL, 0) == 0) {
            return (int)id;
        }
    }
    return -1;
}

#ifndef VRAM_MB_DEFAULT
#define VRAM_MB_DEFAULT 256
#endif
#define VRAM_MB_MIN 256          /* fixed floor (UMA model target) */
#define VRAM_MB_MAX 4096

static const char *const g_dirs[] = {
    "/mnt/usb0/ps4-uefi/", "/mnt/usb1/ps4-uefi/",
    "/data/ps4-uefi/", "/user/system/boot/ps4-uefi/", 0
};

static int read_first(const char *name, char **ptr, unsigned long long *sz,
                      char *found, int foundsz)
{
    for (int d = 0; g_dirs[d]; d++) {
        char path[128];
        int n = 0;
        for (const char *p = g_dirs[d]; *p && n < 100; p++) path[n++] = *p;
        for (const char *p = name; *p && n < 126; p++) path[n++] = *p;
        path[n] = 0;
        if (read_file(path, ptr, sz) == 0 && *sz) {
            for (int i = 0; i < foundsz - 1 && path[i]; i++) { found[i] = path[i]; found[i + 1] = 0; }
            return 0;
        }
    }
    return -1;
}

#ifdef EMBED_PHASE4
asm(".section .rodata\n.balign 16\nphase4_blob:\n.incbin \"" EMBED_PHASE4 "\"\nphase4_blob_end:\n.text\n");
extern char phase4_blob[], phase4_blob_end[];
#endif

static int is_bzimage(const char *p, unsigned long long sz)
{
    return sz > 0x400 && p[0x202] == 'H' && p[0x203] == 'd' && p[0x204] == 'r' && p[0x205] == 'S';
}

/* Wrap a flat phase4 payload.bin in the setup header the kexec thunk reads
 * (setup_sects, syssize, cmdline_size); same fields as phase4/mkbzimage.py.
 * Only built in memory: there is no bzImage file any more. */
static char *wrap_flat(const char *pm, unsigned long long pmsz, unsigned long long *outsz)
{
    unsigned long long len = (pmsz + 15) & ~15ULL;
    unsigned long long total = 1024 + len;
    char *b = mmap(NULL, total, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (b == MAP_FAILED || !b) return 0;
    for (unsigned long long i = 0; i < 1024; i++) b[i] = 0;
    for (unsigned long long i = 0; i < pmsz; i++) b[1024 + i] = pm[i];
    for (unsigned long long i = pmsz; i < len; i++) b[1024 + i] = 0;
#define PUT8(o, v)  (*(u8 *)(b + (o)) = (u8)(v))
#define PUT16(o, v) (*(u16 *)(b + (o)) = (u16)(v))
#define PUT32(o, v) (*(u32 *)(b + (o)) = (u32)(v))
    PUT8(0x1F1, 1);                 /* setup_sects */
    PUT32(0x1F4, len / 16);         /* syssize */
    PUT16(0x1FE, 0xAA55);
    PUT8(0x200, 0xEB);              /* jump: prepare_boot_params() copies */
    PUT8(0x201, 0x66);              /* the header up to 0x202 + 0x66      */
    b[0x202] = 'H'; b[0x203] = 'd'; b[0x204] = 'r'; b[0x205] = 'S';
    PUT16(0x206, 0x020F);
    PUT8(0x211, 1);                 /* LOADED_HIGH */
    PUT32(0x214, 0x100000);         /* code32_start */
    PUT32(0x230, 0x200000);         /* kernel_alignment */
    PUT8(0x234, 1);                 /* relocatable_kernel */
    PUT8(0x235, 21);
    PUT16(0x236, 1);                /* XLF_KERNEL_64 */
    PUT32(0x238, 2047);             /* cmdline_size */
    *(u64 *)(b + 0x258) = 0x1000000;   /* pref_address */
#undef PUT8
#undef PUT16
#undef PUT32
    *outsz = total;
    return b;
}

static int vram_valid(int mb)
{
    return mb >= VRAM_MB_MIN && mb <= VRAM_MB_MAX && (mb & (mb - 1)) == 0;
}

static void append(char *dst, int cap, const char *s)
{
    int n = 0;
    while (dst[n]) n++;
    while (*s && n < cap - 1) dst[n++] = *s++;
    dst[n] = 0;
}

static void append_dec(char *dst, int cap, int v)
{
    char t[12]; int n = 0;
    if (v == 0) t[n++] = '0';
    while (v > 0) { t[n++] = '0' + v % 10; v /= 10; }
    char r[12]; int k = 0;
    while (n) r[k++] = t[--n];
    r[k] = 0;
    append(dst, cap, r);
}

int main(void)
{
    struct sigaction sa = { .sa_handler = SIG_IGN, .sa_flags = 0 };
    sigaction(SIGSTOP, &sa, NULL);
    sigaction(SIGTERM, &sa, NULL);
    sigaction(SIGKILL, &sa, NULL);

    u16 fw_ver = get_firmware();
    u16 norm   = normalize_fw_ver(fw_ver);

    g_fw = find_offsets_by_fw(norm);
    if (!g_fw) {
        alert("ps4-uefi: unsupported firmware version (no offset table entry).");
        return 1;
    }

    get_kexec_blob(norm, &g_kexec_s, &g_kexec_e);
    if (!g_kexec_s || g_kexec_s == g_kexec_e) {
        alert("ps4-uefi: no kexec blob for this firmware.");
        return 1;
    }
    int sb_val = get_sb_id();

    /* 1. the loader image */
    char where[128] = "embedded";
    char *img = NULL; unsigned long long img_size = 0;
    if (read_first("phase4.bin", &img, &img_size, where, sizeof(where)) &&
        read_first("bzImage", &img, &img_size, where, sizeof(where))) {
#ifdef EMBED_PHASE4
        img = phase4_blob;
        img_size = phase4_blob_end - phase4_blob;
#else
        alert("ps4-uefi: phase4.bin not found\n(USB ps4-uefi/, /data/ps4-uefi/)");
        return 1;
#endif
    }
    char *kernel = img; unsigned long long kernel_size = img_size;
    if (!is_bzimage(img, img_size)) {
        kernel = wrap_flat(img, img_size, &kernel_size);
        if (!kernel) { alert("ps4-uefi: out of memory"); return 1; }
    }

    /* 2. VRAM carve-out: vram.txt, decimal MiB */
    int vram_mb = VRAM_MB_DEFAULT;
    char vwhere[128] = "default";
    char *vramstr = NULL; unsigned long long vramstr_size = 0;
    if (read_first("vram.txt", &vramstr, &vramstr_size, vwhere, sizeof(vwhere)) == 0) {
        int v = my_atoi(vramstr);
        if (vram_valid(v))
            vram_mb = v;
        else if (v > 0 && v < VRAM_MB_MIN)
            vram_mb = VRAM_MB_MIN;      /* below the floor: clamp */
        /* anything else: default */
    }

    /* 3. command line for phase4 */
    static char cmdline[256];
    cmdline[0] = 0;
    /* ps4.vram= only for a vram.txt: without one phase4 takes the size from the e820 hole
     * (automatic), and UEFI Setup's "GPU memory" may change it later on a warm re-entry. */
    append(cmdline, sizeof(cmdline), "ps4.loader=uefi-payload");
    if (vramstr) {
        append(cmdline, sizeof(cmdline), " ps4.vram=");
        append_dec(cmdline, sizeof(cmdline), vram_mb);
    }
    /* early display (phase4 brings HDMI up and shows the boot log on colour bars):
     * Pass an explicit value even to older phase4 overrides. */
    {
        char *ec = NULL; unsigned long long ec_size = 0; char ewhere[128];
        if (read_first("earlycon.txt", &ec, &ec_size, ewhere, sizeof(ewhere)) == 0 && ec_size > 0 && ec[0] == '1' &&
            (ec_size == 1 || ec[1] == '\n' || ec[1] == '\r'))
            append(cmdline, sizeof(cmdline), " ps4.earlycon=1");
        else
            append(cmdline, sizeof(cmdline), " ps4.earlycon=0");
    }

    {
        static char msg[400];
        msg[0] = 0;
        append(msg, sizeof(msg), "ps4-uefi payload\nimage: ");
        append(msg, sizeof(msg), where);
        append(msg, sizeof(msg), "\nVRAM: ");
        append_dec(msg, sizeof(msg), vram_mb);
        append(msg, sizeof(msg), " MiB (");
        append(msg, sizeof(msg), vwhere);
        append(msg, sizeof(msg), ")\nShutting down to boot UEFI...");
        alert(msg);
        log_msg(msg);
    }

    kexec(kernel_main, (void *)0);

    long x, y;
    struct thr_param thr = {
        .start_func = reboot_thread,
        .arg        = NULL,
        .stack_base = mmap(NULL, 16384, PROT_READ | PROT_WRITE,
                           MAP_PRIVATE | MAP_ANONYMOUS, -1, 0),
        .stack_size = 16384,
        .tls_base   = NULL,
        .tls_size   = 0,
        .child_tid  = &x,
        .parent_tid = &y,
        .flags      = 0,
        .rtp        = NULL,
    };
    thr_new(&thr, sizeof(thr));
    kexec_load(kernel, kernel_size, NULL, 0, cmdline,
               pack_kexec_args(vram_mb, fw_ver, sb_val));
    for (;;);
}
