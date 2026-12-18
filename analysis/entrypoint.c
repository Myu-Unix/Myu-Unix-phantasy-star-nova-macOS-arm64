/*
 * Phantasy Star Nova (PCSG00351) v1.05 — hand-lifted boot path of NovaMRom.
 *
 * Source: rom/patch/PCSG00351/eboot.bin, addresses at link base 0x81000000.
 * Lifted by reading annotated disassembly (tools/disasm.py) — NOT compilable;
 * it documents behaviour. Names: analysis/names.json. Unknown things are sub_XXXXXXXX.
 * Confidence markers: [sure] read directly from code, [guess] interpretation.
 */
#include <stdint.h>
typedef int bool_t;

/* ---------------------------------------------------------------- globals */
extern void    *__dso_handle;                 /* 0x82526fa8 (bss)                         */
extern uint32_t __stack_chk_guard;            /* 0x822eda14                               */
extern int      g_argc;                       /* 0x82472d38                               */
extern char    *g_argv[32];                   /* 0x82472d3c (max 31 args + NULL)           */
extern void   (*__init_array_start[])(void);  /* 0x82494178, 1460 entries to 0x82495848   */
extern void   (*__preinit_array_start[])(void);/* 0x82494178..0x82494178 — empty          */
extern struct Application *g_Application;     /* 0x82473c78  (set by Application ctor)    */
extern struct TaskSystem  *g_TaskSystem;      /* 0x82473c6c  [guess: fiber/task manager]  */
extern uint16_t g_cmdline_p_value;            /* 0x8249c25e                               */
extern int      g_exitRequest;                /* 0x8249c264  1 or 2 ends Run()            */
extern uint32_t g_rngSeed;                    /* 0x8249c578                               */

/* ------------------------------------------------- module_start 0x819b78a0 */
/* Exported as the module entry (NID 0x935CD196). Thumb. Tail-calls crt0.        */
int module_start(unsigned args, const char *argp)          /* [sure] */
{
    crt0_start(args, argp);   /* bl 0x819b770c; never returns (exit) */
}

/* -------------------------------------------------- crt0_start 0x819b770c */
/* SNC crt0 (crt0_main_snc). argp is a packed buffer of NUL-separated strings.   */
void crt0_start(unsigned args, const char *argp)           /* [sure] */
{
    __dso_handle = &__dso_handle;
    __cxa_set_dso_handle_main(&__dso_handle);               /* SceLibc */

    if (/* module TLS template present: *(0x82472dbc) */ 1) {
        if (_sceLdTlsRegisterModuleInfo(__dso_handle, /*tls info*/ 0, 1) != 0)
            abort();
    }

    /* split argp into argv[] (max 31 entries), argc */
    g_argc = 0;
    const char *p = argp;
    while (g_argc < 31 && (p - argp) < (int)args) {
        g_argv[g_argc++] = (char *)p;
        p += strlen(p) + 1;
    }
    g_argv[g_argc] = 0;

    /* Optional preload-module list: weak symbols, both NULL in this build (movw/movt #0),
     * so the sceKernelLoadStartModule loop ("Preload module failed 0x%08x : %s") is dead. */

    for (void (**f)(void) = __preinit_array_start; f < __init_array_start; ++f) if (*f) (*f)();
    for (void (**f)(void) = __init_array_start; f < __init_array_end;   ++f) if (*f) (*f)();
    /* ^ 1460 static constructors. One of them, _GLOBAL__sub_I_NovaApplication (0x81aee0d2),
     *   constructs the application object — see below.                                */

    exit(main(g_argc, g_argv));                              /* SceLibc::exit */
}

/* ------------------------------------- _GLOBAL__sub_I_NovaApplication 0x81aee0d2 */
/* Static initializer of the TU that defines the game's Application subclass.     */
static void _GLOBAL__sub_I_NovaApplication(void)          /* [sure] */
{
    std::ios_base::Init ctor + atexit;  std::_Winit ctor + atexit;
    NovaApplication_ctor(&g_NovaApplicationInstance);      /* 0x824c4390 (bss) */
    /* TSingleton<NovaApplication> registration */
    if (TSingleton_m_pInstance)                            /* 0x82494168 */
        Assert_Fail("...Framework\\TSingleton.h", 0x13, "m_pInstance isn't null.(%08x)", ...);
    g_NovaApplicationInstance.vtbl = vtbl_NovaApplication; /* 0x8246b1a8 */
    TSingleton_m_pInstance = &g_NovaApplicationInstance;
    __aeabi_atexit(&g_NovaApplicationInstance, NovaApplication_dtor /*0x822e8230*/, &__dso_handle);
    /* ...more function-local statics follow (guarded by __cxa_guard_*)... */
}

/* --------------------------------------------- Application 0x81a06b2a (ctor) */
/* Framework base class (Framework/Application.cpp). Built without RTTI.          */
struct Application {
    void   **vtbl;         /* +0x00 */
    const char *rootPath;  /* +0x04  "app0:" after SetRootPath                  */
    uint8_t  _08;
    uint32_t mainHeapSize; /* +0x0c  0x0c000000 (192 MiB) via ConfigureMemory     */
    uint32_t _10[5];       /* +0x10..+0x20 copied from 0x823cef34/38 (rodata)     */
    uint32_t cfg[0x18];    /* +0x24..+0x88 buffer/pool sizes (0x17f,0x200,5,6,0x2800,0x65,0x80,
                                             0x1fd,0x300,0x97,0x100,0x10,0x11,0xbb9,0x1450,…) */
    uint8_t  _8c, _90;
    uint32_t _94;          /* 0x1400                                             */
    uint32_t key0, key1;   /* +0x98 0x13578642, +0x9c 0x34829314 [guess: net/crypto constants] */
    uint32_t _a0;
    const char *askaFile;  /* +0xa4 "aska0000.bin"                               */
    uint16_t _c4[10];      /* +0xc4.. 1,0x400,10000,8,0x40×5,4,0x10              */
    uint32_t _dc, _e0;     /* 0x82, 10                                           */
    uint32_t mainThreadId; /* +0xe4 set in main()                               */
    uint8_t  initializing; /* +0xe8                                             */
    uint8_t  _e9;
};
/* vtable slots (byte offset):  Application base (0x8241e820) | NovaApplication (0x8246b1a8)
 *   +0x00 dtor (complete)       0x8201fead                    | 0x822e8231
 *   +0x04 dtor (deleting)       0x8201febd                    | 0x822e82c9
 *   +0x08 ConfigureMemory       nullsub                       | NovaApplication_ConfigureMemory
 *   +0x0c OnPreInitialize       nullsub                       | nullsub
 *   +0x10 Run                   nullsub                       | NovaApplication_Run
 *   +0x14 OnExit                nullsub                       | nullsub
 *   +0x18 OnMemoryInit          nullsub                       | nullsub
 *   +0x1c ?                     nullsub                       | nullsub
 *   +0x20 ?                     return_false                  | return_false
 * (nullsub 0x81b1dd98 is a shared `bx lr`; slot names are [guess] from call sites.)  */

/* ------------------------------------------------------------ main 0x81a074ae */
int main(int argc, char **argv)                            /* [sure] */
{
    *(int *)0x8249c488 = argc;
    *(char ***)0x824742a8 = argv;

    /* scan args from the last one down for "-p<n>" / "/p<n>" / "-P<n>" / "/P<n>" */
    for (int i = argc - 1; i > 0; --i) {
        const char *a = argv[i];
        if ((a[0] == '-' || a[0] == '/') && (a[1] == 'p' || a[1] == 'P')) {
            unsigned long v = _Stoul(a + 2, 0, 10);
            if (v > 0 && v <= 0xffff) g_cmdline_p_value = (uint16_t)v; /* [guess] port */
            break;
        }
    }

    if (!Application_Initialize() || !return_true()) {
        main_shutdown_1(); main_shutdown_2(); main_shutdown_3();
        return 1;
    }
    if (g_Application) {
        g_Application->mainThreadId = Thread_GetCurrentId();  /* sceKernelGetThreadId */
        g_Application->vtbl->Run(g_Application);             /* NovaApplication_Run   */
    }
    main_shutdown_1(); main_shutdown_2(); main_shutdown_3();
    return 0;
}

/* ----------------------------------------- Application_Initialize 0x81a06076 */
bool_t Application_Initialize(void)                       /* [sure] structure */
{
    Application *app = g_Application;
    app->vtbl->ConfigureMemory(app);   /* NovaApplication: mainHeapSize = 192 MiB, cfg+0x6c = 0x58 */
    app->initializing = 1;
    if (!Memory_Initialize()) return 0;          /* creates g_DefaultHeap */
    sub_81ac8a30();                              /* CriticalSection setup */
    Application_SetRootPath_app0(app);           /* app->rootPath = "app0:" */
    app->vtbl->OnPreInitialize(app);
    if (!sub_81a21784()) return 0;               /* trivial: set a default pointer */

    SceAppUtilInitParam ip = {0}; SceAppUtilBootParam bp = {0};
    if (sceAppUtilInit(&ip, &bp) != 0 || !g_Application) return 0;
    *(const char **)0x82473c64 = g_Application->rootPath;
    sub_81a236de();                              /* threading: sceSysmoduleLoadModule + main event flag */

    SceDateTime t; Rtc_GetLocalTime(&t);         /* sceRtcGetCurrentClockLocalTime */
    g_rngSeed = f(t) /* 0x09534C85 * packed(date) + 0x09535932 */;
    sub_81a20d02();
    uint32_t key[4] = { packed(t) ... , t.microsecond / 1000 ... };
    sub_81a210f4(key, 4);                        /* [guess] Mersenne-Twister init_by_array(key, 4) */

    if (!return_true())          return 0;
    if (!Gxm_Initialize())       return 0;       /* 0x81a24ef4: sceGxmInitialize, CDRAM, ring buffers,
                                                    shader patcher; "Aska_GxmMain", "Aska::Swap Sema" */
    if (!sub_81a08856())         return 0;
    if (!sub_81a0efb4())         return 0;

    if (!g_TaskSystem) {
        void *m = Memory_Alloc(0x4c0);
        g_TaskSystem = m ? TaskSystem_ctor(m) : 0;   /* sceFiberGetSelf, LwMutex [guess: fiber scheduler] */
        if (!g_TaskSystem || !g_TaskSystem->_310)                 return 0;
        if (!sub_81a2207c(g_TaskSystem, 8))                       return 0;
        if (!sub_81a23338(g_TaskSystem->_d0))                     return 0; /* event flag */
        if (!sub_81a0e9a0())                                      return 0; /* "%u.%u.%u.%u" (IP/version) */
    } else return 0;

    /* ~35 subsystem initialisers, each `if (!f()) return 0;`, in this order:            */
    /* 0x81a0df7a (threads/"Aska")  0x81a2179e  0x81a52654 (worker thread)  0x81a9c07a   */
    /* sub_81a220d8(g_TaskSystem, 0x8249c254, 0)  0x81a8d962  0x81aaa958                 */
    /* Disc_LoadF00001F00002 0x81b199ec  ("%s/disc1/f00001.bin", "%s/disc1/f00002.bin")   */
    /* 0x81a1f226 0x81aab822 0x81aa2c66 (GXM sync objects, "Barrier") 0x81a33542          */
    /* 0x81a5190c 0x81a6306c 0x81a6b02a 0x81a69978 0x81a11d22 0x81a8a166 0x81a242bc       */
    /* 0x81a1eed6 0x81a69e50 0x81a90de0 0x81a075fa 0x81a7a752 0x81a3effa 0x81a05f74       */
    /* 0x81a6d068 0x81ac1d86 0x81a90e58 0x81a87388 0x81a33e8c 0x81a77854 sub_81a0d940(16) */
    /* ShaderCache_Initialize_AHSL(*(void**)0x82491d10)  ("AHSLDiskCacheVita")            */
    return 1;
}

/* ------------------------------------------ NovaApplication_Run 0x81aee048 */
void NovaApplication_Run(Application *self)               /* [sure] structure */
{
    sub_81aee280();                             /* game setup (math-heavy: tanf/atanf/_FLog) */
    TaskSystem *ts = g_TaskSystem;
    void *root = Memory_Alloc(0x100);
    root = root ? sub_81aed4c8(root) : 0;      /* [guess] root task / scene object          */
    sub_81a21a24(ts, root);                     /* register root task                       */
    g_TaskSystem->vtbl[0x24/4](g_TaskSystem, 0x800);

    do {                                        /* ===== MAIN LOOP ===== */
        sub_81a71d2a(*(void **)0x824779ac);     /* per-frame update: process time, semaphores */
        void *d0 = g_TaskSystem->_d0;
        d0->vtbl[0x44/4](d0);                   /* [guess] run frame / wait vsync+flip      */
    } while (!(g_exitRequest >= 1 && g_exitRequest <= 2));

    g_Application->vtbl->OnExit(g_Application);
    void *o = *(void **)0x82493ecc;
    if (o) o->vtbl[0x1c/4](o, 0);
}

/* =========================================================================
 * Frame scheduling and display (second pass)
 * ========================================================================= */

/* ----------------------------------------- TaskSystem_Tick 0x81a23014 */
/* vtbl_TaskSystem (0x8241f2f8) slot +0x44. Called once per iteration of the
 * NovaApplication_Run loop through g_TaskSystem->_d0 (the active TaskSystem).   */
struct Task {
    void   **vtbl;     /* +0x34 Update(phase) | +0x3c WorkerLaneMask() */
    /* ... */
    uint16_t flags;    /* +0x14  bit1 = skip/dead, bit4 = runs on its own fiber */
    void    *fiber;    /* +0x18  SceFiber* when flags & 0x10                     */
    int      phase;    /* +0x1c  phase being run (written before switching)      */
};
void TaskSystem_Tick(TaskSystem *ts)                      /* [sure] structure */
{
    if (!ts->mainFiber /*+0x310*/) return;
    /* 1. 32 worker lanes: wake lanes that have pending work (bitmask +0x1e8/+0x1ec,
     *    per-lane Event objects at +0xe8 + 8*i)                                     */
    /* 2. count tasks over the chain of systems (+0xd8 next, +0xac count);
     *    grow the per-frame arrays via vtbl+0x24 if count > capacity (+0xcc)       */
    for (int phase = 0; phase < 32; ++phase) {            /* phase lists at +0xc8 */
        for (Task **it = phase_begin(phase); it != phase_end(phase); ++it) {
            Task *t = *it;
            if (!t || (t->flags & 2)) continue;
            if (t->flags & 0x10) {                         /* fiber task */
                if (t->fiber) {
                    ts->fiberTasksRun++;                   /* +0x39c */
                    int lane = first lane > phase in t->vtbl->WorkerLaneMask(t);
                    ts->laneCounter[lane]++;               /* +0x31c[lane] */
                    t->phase = phase;
                    Fiber_SwitchTo(t->fiber);              /* sceFiberRun/Switch/ReturnToThread */
                }
            } else {
                t->vtbl->Update(t, phase);                 /* slot +0x34 */
            }
            /* drain the 64-entry lock-free ready ring (+0x3a4 write idx, +0x3a8 read
             * idx, entries +0x3ac, occupancy bitmask +0x4ac; ldrex/strex)           */
            TaskSystem_ResumeReadyFibers(ts);
        }
        /* barrier: atomic dec of +0x4b4; wait on Event +0x314 until workers finish */
    }
    /* 3. end-of-frame callbacks: list at +0xe4, each entry {obj, arg}, obj->vtbl[0](obj, arg) */
    if (!ts->_cc) Memory_Free(ts->_c0);                    /* 0x81a19f7e */
}

/* ------------------------------------------- Fiber_SwitchTo 0x81a23768 */
void Fiber_SwitchTo(SceFiber *target)                     /* [sure] */
{
    __tls_get_addr(&tls_0x82495858);
    if (!target) return;
    SceFiber *self;
    if (sceFiberGetSelf(&self) != 0 || !self)  sceFiberRun(target, 0, &ret);      /* from a plain thread */
    else if (target == &g_ThreadFiberSentinel)  sceFiberReturnToThread(0, &ret);  /* back to the thread  */
    else if (target != self)                    sceFiberSwitch(target, 0, &ret);  /* fiber → fiber       */
}

/* ------------------------------------------- Gxm_InitDevice 0x81a24ab4 */
/*  SceGxmInitializeParams { flags 0, displayQueueMaxPendingCount 2,
 *                           displayQueueCallback Gxm_DisplayQueueCallback,
 *                           displayQueueCallbackDataSize 0x18, parameterBufferSize 16 MiB }
 *  Memory blocks (sceKernelAllocMemBlock; type 0x0C208060 = USER_RW_UNCACHE,
 *                 0x09408060 = USER_CDRAM_RW):
 *     "ringBuffer"      0x2A0000  uncached  → sceGxmMapMemory (VDM/vertex/fragment rings)
 *     "fragmentBuffer"  0x4000    uncached  → sceGxmMapFragmentUsseMemory
 *     "patcherHost"     0x20000   uncached  → sceGxmMapMemory
 *     (vertex USSE)     0x40000   uncached  → sceGxmMapVertexUsseMemory + fragment USSE
 *     "Aska_CDRAM"      0x6000000 CDRAM     → sceGxmMapMemory   (96 MiB)
 *     "Aska_GxmMain"    0x1A00000 uncached                      (26 MiB)
 *  Then sceGxmCreateContext, sceGxmShaderPatcherCreate, sceDisplayGetRefreshRate,
 *  and RenderCallBack_CreateThread (thread "Aska::RenderCallBack", entry 0x81aaa94a).  */

/* ------------------------------------------- GxmDevice_Flip 0x81aa9320 */
bool GxmDevice_Flip(GxmDevice *dev, uint8_t flag)         /* [sure] */
{
    bool pending = dev->flipPending;                      /* +0x28cec */
    if (pending) {
        dev->flipPending = 0;
        RenderTarget *rt = dev->currentTarget;            /* +0x28ce8 */
        struct { GxmDevice *dev; void *base; uint32_t pitch, width, height; uint8_t flag; } cb;
        cb.dev = dev;
        if (dev->blankNextFlip /* +0x28ced */) { sceGxmPadHeartbeat(0, 0); cb.base = 0; }
        else {
            sceGxmPadHeartbeat(&rt->colorSurface, rt->syncObj /*+0x44*/);
            cb.base = rt->fbBase /*+0x54*/; cb.pitch = rt->pitch /*+0x68*/;
            cb.width = rt->width /*+0x64*/; cb.height = rt->height /*+0x66*/; cb.flag = flag;
        }
        sceGxmDisplayQueueAddEntry(dev->prevSync /*+0x28cf4*/, rt->syncObj, &cb);
        dev->prevSync = rt->syncObj;
        dev->bufferBusy[dev->backIndex] = 1;              /* +0x28cf0[idx] */
    }
    dev->backIndex = (dev->backIndex + 1) % 2;            /* double buffering, +0x28cf2 */
    if (dev->bufferBusy[dev->backIndex]) {                /* wait for that buffer to be shown */
        dev->bufferBusy[dev->backIndex] = 0;
        Event_Reset(&dev->flipEvent /*+0x28ce0*/);
        sceKernelSignalSema(dev->callbackSema /*+0x28cdc*/, 1);
        Event_Wait(&dev->flipEvent, 0);
    }
    return pending;
}

/* --------------------------------- Gxm_DisplayQueueCallback 0x81aa9412 */
/* Runs on the GXM display-queue thread. THE place to present the Vulkan swapchain. */
void Gxm_DisplayQueueCallback(const struct FlipData *d)   /* [sure] */
{
    sceKernelWaitSema(d->dev->callbackSema, 1, 0);
    if (!d->base) {                                       /* blank */
        sceDisplaySetFrameBuf(0, SCE_DISPLAY_SETBUF_NEXTFRAME);
        sceDisplayWaitVblankStart();
        g_lastWidth = 0;
    } else {
        SceDisplayFrameBuf fb = { sizeof fb, d->base, d->pitch, 0 /*A8B8G8R8*/, d->width, d->height };
        bool sameMode = (g_lastWidth == d->width && g_lastHeight == d->height); /* 0x824c3e98/9c */
        g_lastWidth = d->width; g_lastHeight = d->height;
        /* same resolution and no vsync request → try an immediate swap; otherwise (or if that
         * fails) swap at the next vblank and wait for it                                  */
        if (d->flag || !sameMode || sceDisplaySetFrameBuf(&fb, SCE_DISPLAY_SETBUF_IMMEDIATE) != 0) {
            sceDisplaySetFrameBuf(&fb, SCE_DISPLAY_SETBUF_NEXTFRAME);
            sceDisplayWaitVblankStart();
        }
    }
    Event_Set(&d->dev->flipEvent);                         /* 0x81a0d76e */
}
