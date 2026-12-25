/* Host checks against video.c's actual FIFO code. Port I/O, PCI and clock are
 * mocked; no VM, display or privileged instruction is needed. */
#include "kernel.h"
int printf(const char *, ...);
void *malloc(size_t);
void free(void *);
static void fake_outl(uint16_t port,uint32_t value);
static uint32_t fake_inl(uint16_t port);
static void fake_outw(uint16_t port,uint16_t value) { (void)port;(void)value; }
static uint16_t fake_inw(uint16_t port) { (void)port;return 0; }
#define outl fake_outl
#define inl fake_inl
#define outw fake_outw
#define inw fake_inw
#include "../src/kernel/video.c"
#undef outl
#undef inl
#undef outw
#undef inw

static uint32_t memory[4096],registers[96],reads[96],writes[96],selected,now;
static uint32_t seen[4096],nseen,kicks;
static bool consume,ack_fences;
static int checks,failures;
static pci_dev_t test_pci[3];
static uint32_t test_bars[3][6];
static int test_pci_count,config_writes,claims;
static void check(const char *name,bool good) {
    checks++;if(!good){printf("FAIL %s\n",name);failures++;}
}
static void fake_outl(uint16_t port,uint32_t value) {
    if(port==svga_io){selected=value;return;}
    if(port!=svga_io+1||selected>=ARRAY_LEN(registers))return;
    registers[selected]=value;writes[selected]++;
    if(selected==S_CONFIG_DONE&&value)memory[F_CAPS]=0x41;
    if(selected!=S_SYNC)return;
    kicks++;
    if(!consume)return;
    uint32_t first=nseen;
    while(fifo[F_STOP]!=fifo[F_NEXT]&&nseen<ARRAY_LEN(seen)) {
        uint32_t at=fifo[F_STOP];seen[nseen++]=fifo[at/4];
        fifo[F_STOP]=at+4==fifo[F_MAX]?fifo[F_MIN]:at+4;
    }
    if(ack_fences&&nseen-first==2&&seen[first]==30)fifo[F_FENCE]=seen[first+1];
}
static uint32_t fake_inl(uint16_t port) {
    if(port!=svga_io+1||selected>=ARRAY_LEN(registers))return 0;
    reads[selected]++;return registers[selected];
}
uint32_t timer_ticks(void) { return now++; }
void *kmalloc(size_t n) { return malloc(n); }
void kfree(void *p) { free(p); }
void klog(const char *fmt,...) { (void)fmt; }
void paging_set_uncached(uintptr_t p) { (void)p; }
uintptr_t paging_map_framebuffer(uint64_t p,uint32_t n,bool *wc) { (void)n;if(wc)*wc=true;return (uintptr_t)p; }
uintptr_t paging_map_mmio(uint64_t p,uint32_t n) { (void)n;return (uintptr_t)p; }
void gfx_refresh_framebuffer(void) { }
void gpu3d_init(void) { }
gpu_device_t *gpu_best_device(void) { return NULL; }
bool gpu_set_mode(gpu_device_t *d, gpu_mode_t *m) { (void)d; (void)m; return false; }
bool gpu_present(gpu_device_t *d, int x, int y, int w, int h) { (void)d; (void)x; (void)y; (void)w; (void)h; return false; }
int gpudetect_probe_all(const pci_dev_t *d, int n) { (void)d; (void)n; return 0; }
int gpudetect_summary(int i, char *b, int c) { (void)i; (void)b; (void)c; return 0; }
bool amdgpu_cmdline_requested(void) { return false; }
bool amdgpu_match(const pci_dev_t *p) { (void)p; return false; }
bool amdgpu_probe(const pci_dev_t *p) { (void)p; return false; }
bool amdgpu_available(void) { return false; }
bool amdgpu_3d_stage_requested(void) { return false; }
const char *amdgpu_status(void) { return ""; }
void amdgpu_diagnostics(char *o, size_t c) { (void)o; (void)c; }
bool nouveau_cmdline_requested(void) { return false; }
bool nouveau_match(const pci_dev_t *p) { (void)p; return false; }
bool nouveau_probe(const pci_dev_t *p) { (void)p; return false; }
const char *nouveau_status(void) { return ""; }
void nouveau_diagnostics(char *o, size_t c) { (void)o; (void)c; }
bool virtgpu_match(const pci_dev_t *p) { (void)p;return false; }
bool virtgpu_init(pci_dev_t *p,int w,int h,uintptr_t *a,uint32_t *pi,uint32_t *mw,uint32_t *mh,uint32_t *v) { (void)p;(void)w;(void)h;(void)a;(void)pi;(void)mw;(void)mh;(void)v;return false; }
bool virtgpu_set_mode(int w,int h,uintptr_t *a,uint32_t *p) { (void)w;(void)h;(void)a;(void)p;return false; }
void virtgpu_update(int x,int y,int w,int h) { (void)x;(void)y;(void)w;(void)h; }
const driver_t drv_virtgpu = { "virtgpu", "stub", DC_DISPLAY, "PCI", NULL };
static bool intel_stub_match,intel_stub_probe;
static int intel_stub_calls;
static const driver_t *last_claim_drv;
static bool intel_stage_display, intel_stage_modeset;
bool intelgpu_match(const pci_dev_t *p) { return intel_stub_match&&p&&p->vendor==0x8086&&p->device==0x1916; }
bool intelgpu_probe(const pci_dev_t *p) { (void)p;intel_stub_calls++;return intel_stub_probe; }
bool intelgpu_available(void) { return false; }
bool intelgpu_stage_display_active(void) { return intel_stage_display; }
bool intelgpu_stage_modeset_active(void) { return intel_stage_modeset; }
const char *intelgpu_name(void) { return "Intel Skylake GT2"; }
const char *intelgpu_status(void) { return "stub failure"; }
const driver_t drv_intelgpu = { "intelgpu", "stub", DC_DISPLAY, "PCI", NULL };
int pci_list(pci_dev_t **p) { *p=test_pci;return test_pci_count; }
uint32_t pci_cfg_read(uint8_t b,uint8_t d,uint8_t f,uint8_t o) {
    for(int i=0;i<test_pci_count;i++)if(test_pci[i].bus==b&&test_pci[i].dev==d&&test_pci[i].fn==f&&o>=0x10&&o<0x28)return test_bars[i][(o-0x10)/4];
    return 0;
}
void pci_cfg_write(uint8_t b,uint8_t d,uint8_t f,uint8_t o,uint32_t v) { (void)b;(void)d;(void)f;(void)o;(void)v;config_writes++; }
void dev_claim(const pci_dev_t *p,const driver_t *d,const char *n) { (void)p;(void)n;last_claim_drv=d;claims++; }
fb_info_t fb_info;
bootinfo_t bootinfo;
bool boot_safe_mode;

static void reset(void) {
    memset(memory,0,sizeof memory);memset(registers,0,sizeof registers);
    memset(reads,0,sizeof reads);memset(writes,0,sizeof writes);
    fifo=memory;fifo_size=sizeof memory;svga_io=0x1000;svga_on=true;svga_caps=0x8000;svga_fifo_caps=0x41;
    memory[F_MIN]=F_NUM_REGS*4;memory[F_MAX]=sizeof memory;
    memory[F_NEXT]=memory[F_STOP]=memory[F_MIN];memory[F_CAPS]=0x41;
    memory[16]=0xDEADBEEF;registers[24]=0x1234; /* obsolete host data/cursor ID, NOT errors */
    now=selected=nseen=kicks=0;consume=ack_fences=true;
    drv=DRV_SVGA;max_w=2560;max_h=1600;vram=16u<<20;
    test_pci_count=config_writes=claims=0;memset(test_bars,0,sizeof test_bars);memset(test_pci,0,sizeof test_pci);memset(&bootinfo,0,sizeof bootinfo);
    intel_stub_match=intel_stub_probe=false;intel_stub_calls=0;last_claim_drv=NULL;boot_safe_mode=false;
    intel_stage_display=intel_stage_modeset=false;
}
static void intel_selection(void) {
    reset();test_pci_count=1;
    test_pci[0]=(pci_dev_t){.bus=0,.dev=2,.fn=0,.cls=3,.vendor=0x8086,.device=0x1916};
    fb_info.width=1920;fb_info.height=1080;bootinfo.is_efi=true;
    intel_stub_match=intel_stub_probe=true;drv=DRV_NONE;
    video_init();
    check("Gen9 bring-up claims the boot display adapter",claims==1&&last_claim_drv==&drv_intelgpu&&intel_stub_calls==1);
    check("Gen9 bring-up keeps firmware scanout with Basic Display scaling",drv==DRV_NONE&&video_can_set_mode()&&video_mode_ok(1024,768)&&strstr(video_driver_name(),"Intel Skylake GT2"));
    reset();test_pci_count=1;
    test_pci[0]=(pci_dev_t){.bus=0,.dev=2,.fn=0,.cls=3,.vendor=0x8086,.device=0x1916};
    fb_info.width=1920;fb_info.height=1080;bootinfo.is_efi=true;
    intel_stub_match=true;intel_stub_probe=false;drv=DRV_NONE;
    video_init();
    check("failed Gen9 probe falls back to Basic Display",claims==1&&last_claim_drv==&drv_basic_display&&intel_stub_calls==1&&strstr(video_driver_name(),"WRLD Basic Display Driver"));
    reset();test_pci_count=1;
    test_pci[0]=(pci_dev_t){.bus=0,.dev=2,.fn=0,.cls=3,.vendor=0x8086,.device=0x1916};
    fb_info.width=1920;fb_info.height=1080;bootinfo.is_efi=true;
    intel_stub_match=intel_stub_probe=true;boot_safe_mode=true;drv=DRV_NONE;
    video_init();
    check("safe mode skips the Gen9 probe",intel_stub_calls==0&&claims==1&&last_claim_drv==&drv_basic_display);
    reset();test_pci_count=1;
    test_pci[0]=(pci_dev_t){.bus=0,.dev=2,.fn=0,.cls=3,.vendor=0x8086,.device=0x1916};
    fb_info.width=1920;fb_info.height=1080;bootinfo.is_efi=true;bootinfo.cmdline="video=basic";
    intel_stub_match=intel_stub_probe=true;drv=DRV_NONE;
    video_init();
    check("basic recovery skips the Gen9 probe",intel_stub_calls==0&&claims==1&&last_claim_drv==&drv_basic_display);
}
static void display_selection(void) {
    reset();test_pci_count=2;
    test_pci[0]=(pci_dev_t){.bus=0,.dev=1,.cls=3,.vendor=0x8086,.device=0x1234};
    test_pci[1]=(pci_dev_t){.bus=1,.dev=0,.cls=3,.vendor=0x10DE,.device=0x2507};
    fb_info.physical=0xE0000000;test_bars[1][1]=0xE0000008;
    check("boot BAR, not first GPU, owns display",boot_adapter(test_pci,2)==&test_pci[1]);
    check("association never sizes BARs with writes",config_writes==0);
    test_bars[1][1]=0;test_bars[1][2]=0x0020000C;test_bars[1][3]=1;fb_info.physical=0x100200000ull;
    check("64-bit BAR ownership",boot_adapter(test_pci,2)==&test_pci[1]);
    bool io=true;check("64-bit BAR decoder preserves high address",pci_bar64(&test_pci[1],2,&io)==0x100200000ull&&!io);
    check("legacy BAR accessor still refuses high MMIO",pci_bar(&test_pci[1],2,NULL)==0);
    test_bars[0][1]=0xC001;check("I/O BAR decode",pci_bar64(&test_pci[0],1,&io)==0xC000&&io);
    check("invalid BAR index rejected",pci_bar64(&test_pci[0],6,NULL)==0&&pci_bar64(NULL,0,NULL)==0);
    test_bars[0][5]=0xC;check("truncated 64-bit BAR rejected",pci_bar64(&test_pci[0],5,NULL)==0);
    fb_info.physical=0xF0000000;check("ambiguous GPUs are not guessed",boot_adapter(test_pci,2)==NULL);
    test_bars[0][0]=test_bars[1][0]=0xF0000008;check("duplicate BAR match remains ambiguous",boot_adapter(test_pci,2)==NULL);
    check("sole adapter fallback",boot_adapter(test_pci,1)==&test_pci[0]);
    bootinfo.cmdline="verbose video=basic";check("explicit basic recovery recognized",basic_requested());
    bootinfo.cmdline="basicdisplay";check("basic recovery alias",basic_requested());
    bootinfo.cmdline="xvideo=basic video=basic2";check("recovery requires whole token",!basic_requested());
    bootinfo.cmdline="video=basic";drv=DRV_NONE;svga_on=false;bootinfo.is_efi=true;
    video_init();check("forced Basic Display never initializes another GPU",drv==DRV_NONE&&config_writes==0&&!svga_on&&intel_stub_calls==0);
    check("firmware fallback reports driver and software-scaled modes",strstr(video_driver_name(),"WRLD Basic Display Driver")&&video_can_set_mode()&&video_mode_ok(1024,768));
}
static void basic_scaling_tests(void) {
    const uint64_t phys=0xE0000000ull; int w=0,h=0;
    reset();drv=DRV_NONE;
    fb_info=(fb_info_t){.addr=(uintptr_t)phys,.width=1920,.height=1080,.pitch=1920*4,.bpp=32,.physical=phys,
        .red_pos=16,.red_bits=8,.green_pos=8,.green_bits=8,.blue_pos=0,.blue_bits=8};
    video_init();
    check("Basic Display exposes scaled standard desktop modes",video_can_set_mode()&&video_mode_ok(1024,768)&&video_mode_ok(640,480)&&video_mode_ok(1280,720)&&video_mode_ok(1920,1080));
    check("Basic Display refuses modes beyond the firmware scanout",!video_mode_ok(1920,1200)&&!video_mode_ok(2560,1440)&&!video_mode_ok(320,200));
    check("standard mode table is broad and ordered from 640x480",
          video_mode_count()>=30&&video_mode_at(0,&w,&h)&&w==640&&h==480&&video_mode_at(video_mode_count()-1,&w,&h)&&w==3840&&h==2160&&!video_mode_at(-1,&w,&h));
    check("native Basic mode keeps 1:1 scanout",video_set_mode(1920,1080)&&fb_info.width==1920&&fb_info.height==1080&&fb_info.out_width==0&&fb_info.out_height==0);
    check("Basic Display identifies only smaller modes as software scaled",
          !video_mode_scaled(1920,1080)&&video_mode_scaled(1024,768)&&video_mode_scaled(640,480));
    check("Basic Display switches to a software-scaled mode",video_set_mode(1024,768)&&fb_info.width==1024&&fb_info.height==768&&fb_info.out_width==1920&&fb_info.out_height==1080&&fb_info.pitch==1920*4&&fb_info.bpp==32);
    video_scanout_size(&w,&h);check("scanout size reports the firmware mode while scaled",w==1920&&h==1080);
    check("switching back to native clears output scaling",video_set_mode(1920,1080)&&fb_info.out_width==0&&fb_info.out_height==0);
    reset();drv=DRV_NONE;
    fb_info=(fb_info_t){.addr=(uintptr_t)phys,.width=1024,.height=768,.pitch=1024*2,.bpp=16,.physical=phys,
        .red_pos=11,.red_bits=5,.green_pos=5,.green_bits=6,.blue_pos=0,.blue_bits=5};
    video_init();
    check("scaled 16-bit firmware mode preserves bpp, masks and pitch",
          video_set_mode(800,600)&&fb_info.bpp==16&&fb_info.red_pos==11&&fb_info.red_bits==5&&fb_info.green_pos==5&&fb_info.green_bits==6&&fb_info.blue_pos==0&&fb_info.blue_bits==5&&fb_info.pitch==1024*2&&fb_info.out_width==1024&&fb_info.out_height==768);
    reset();intel_stage_display=true;drv=DRV_NONE;
    fb_info=(fb_info_t){.addr=(uintptr_t)phys,.width=1920,.height=1080,.pitch=1920*4,.bpp=32,.physical=phys,
        .red_pos=16,.red_bits=8,.green_pos=8,.green_bits=8,.blue_pos=0,.blue_bits=8};
    video_init();
    check("opt-in Intel display stage disables Basic software scaling",
          !video_can_set_mode()&&!video_mode_ok(1024,768)&&video_mode_ok(1920,1080)&&!video_set_mode(1024,768));
}
int main(void) {
    const uint32_t update[]={1,10,20,30,40};
    reset();check("whole packet submits",video_svga_submit(update,ARRAY_LEN(update)));
    check("whole packet published before host kick",kicks==1&&nseen==ARRAY_LEN(update)&&!memcmp(seen,update,sizeof update));
    check("obsolete DEAD slots never read as status",reads[24]==0);
    check("reservation cleared after publish",memory[F_RESERVED]==0);
    reset();memory[F_NEXT]=memory[F_STOP]=memory[F_MAX]-8;
    check("wrapped packet submits",video_svga_submit(update,ARRAY_LEN(update)));
    check("wrapped packet is contiguous to host",nseen==ARRAY_LEN(update)&&!memcmp(seen,update,sizeof update)&&memory[F_NEXT]==memory[F_MIN]+12);
    reset();consume=false;memory[F_STOP]=memory[F_NEXT]+4;uint32_t prior=memory[F_NEXT];memory[prior/4]=0xBADCAFE;
    check("full FIFO times out",!video_svga_submit(update,ARRAY_LEN(update)));
    check("timeout leaves unpublished packet untouched",memory[F_NEXT]==prior&&memory[prior/4]==0xBADCAFE&&now>=250&&now<260);
    reset();memory[F_NEXT]++;
    check("misaligned NEXT rejected",!video_svga_submit(update,ARRAY_LEN(update))&&kicks==0);
    reset();memory[F_STOP]=memory[F_MAX];
    check("out-of-range STOP rejected",!video_svga_submit(update,ARRAY_LEN(update))&&kicks==0);
    reset();memory[F_MIN]=12;
    check("invalid register/data boundary rejected",!video_svga_submit(update,ARRAY_LEN(update)));
    reset();check("oversized packet rejected",!video_svga_submit(update,65537));
    check("packet larger than ring rejected",!video_svga_submit(update,4096));
    check("null/empty packets rejected",!video_svga_submit(NULL,1)&&!video_svga_submit(update,0));
    svga_on=false;check("inactive FIFO rejected",!video_svga_submit(update,ARRAY_LEN(update)));
    reset();check("fenced completion",video_svga_fence(1,25)&&memory[F_FENCE]==1);
    reset();memory[F_FENCE]=0xFFFFFFFEu;
    check("fence counter wrap",video_svga_fence(0xFFFFFFFFu,25)&&video_svga_fence(0,25)&&video_svga_fence(1,25));
    reset();ack_fences=false;
    check("consumed commands without fence do not complete",!video_svga_fence(1,25)&&now>=25&&now<30);
    reset();svga_fifo_caps=0;check("unsupported fences rejected",!video_svga_fence(1,25)&&kicks==0);
    reset();svga_on=false;svga_fifo_caps=memory[F_CAPS]=0;registers[S_BPL]=1280*4;registers[S_FB_START]=0xE0000000u;
    check("ordinary 2D mode switch",video_set_mode(1280,800));
    check("mode switch refreshes FIFO capabilities",svga_fifo_caps==0x41&&fb_info.width==1280&&fb_info.height==800&&fb_info.pitch==5120);
    check("refreshed fence capability works",video_svga_fence(1,25));
    reset();svga_caps=0;video_svga_cpu_fallback();check("legacy devices do not receive TRACES writes",writes[45]==0);
    svga_caps=0x00200000u;video_svga_cpu_fallback();check("advertised trace fallback enabled",writes[45]==1&&registers[45]==1);
    display_selection();
    intel_selection();
    basic_scaling_tests();
    printf("SVGA transport tests: %s (%d checks)\n",failures?"FAILED":"passed",checks);
    return failures?1:0;
}
