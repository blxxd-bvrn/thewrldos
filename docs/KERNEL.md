# Kernel maturity: preemption, swap and reclaim

This page describes the preemptive scheduler and Linux-page swap/reclaim work added to the
64-bit and 32-bit kernels. Everything here is host- or QEMU-validated; physical-hardware
validation is still a separate step.

## Preemptive scheduler

The cooperative scheduler was replaced by a tick-driven, priority-aware preemptive scheduler:

- **Time slices and priorities.** Each task has a 10 ms default `time_slice`, a priority
  (`0..31`, higher runs first) and `slice_start`. `task_set_time_slice()` and
  `task_set_priority()` are C APIs. The scheduler picks the highest-priority READY task,
  rotating equal priorities round-robin. `task0` is the lowest-priority idle task; when no
  task is runnable the CPU still halts with interrupts enabled and idle time is accounted as
  before.
- **Tick and safe preemption points.** The 250 Hz timer calls `task_scheduler_tick()`, which
  sets `need_resched` when the running task has used its slice and `preempt_count == 0`.
  `task_preempt_check()` is called from every interrupt return (`src/arch/x86_64/isr.asm`,
  `src/arch/i686/isr.asm`) and from the Linux syscall return path (`lx.asm`) with IF=0.
  `src/arch/x86_64/lx.asm` also wraps the Linux syscall body in
  `task_preempt_disable()`/`task_preempt_enable()`, so ring-3 execution is timer-preempted
  while one syscall body remains atomic.
- **Kernel-mode preemption and critical sections.** Per-task `preempt_count` guards mutable
  kernel state. A timer interrupt returning to a task with `preempt_count == 0` can switch
  tasks, preserving the full interrupt frame and FPU state on that task's kernel stack.
  Explicit `task_yield()`/`task_sleep()` still schedule from inside a guarded section.
  - GUI event handling (`wm_run`) is cooperative and holds preemption off.
  - The in-memory VFS wraps every tree/data operation in a `KernelPreemptGuard`
    (`rust/src/kernel/vfsk.rs`), and the network stack guards its single mutable `Stack`
    (`with_stack` in `rust/src/kernel.rs`).
  - `klog()` disables interrupts around the log buffer update.
- **Win32 preemption between API calls.** Win32 programs execute in kernel mode. Their
  imported built-in API functions are bound through generated executable thunks
  (`src/kernel/apithunk.c`, `src/arch/*/apithunk.asm`): the thunk increments
  `preempt_count`, saves the original return address in `task->api_ret_stack`, tail-calls the
  API, and the common return stub restores the return address and decrements the count. As a
  result, app code between built-in API calls is timer-preempted, while each built-in API
  body (window/registry/filesystem updates) is non-preemptible. Data imports are never
  wrapped (a text-range check plus a data-name list), and file-loaded DLLs are unwrapped.
- **Remaining limits.** A long Linux system call, a long built-in Win32 API call, or a
  callback invoked from inside one still runs atomically. Kernel tasks run on the boot CPU
  only; the other CPUs remain parallel compute workers for 3D. There is no OOM killer yet.

## Idle CPU findings and fixes

A QEMU/TCG measurement pass (Task Manager plus host QEMU process CPU time) found
and fixed several remaining CPU-usage problems:

- **Task Manager sample rounding and self-repaint.** `cpu_usage_percent()` used
  `100 - floor(idle*100/dt)`, so one 4 ms tick in a 1 s sample (0.4%) displayed
  as 1%. The Processes-tab hash also included `task->state` (READY/SLEEPING,
  not displayed), causing a full repaint almost every second; that repaint
  pushed another busy tick into the next sample. Busy percentage is now
  rounded to nearest, and the hash covers only displayed fields.
- **Caret blink leak.** A focused text box installed a 500 ms window timer that
  was never cancelled on focus loss or window deactivation. Caret deadlines are
  now tracked separately (`window.blink_next`) and cleared when no active
  focused text box is painted.
- **Linux reclaim rescan storm.** `pmm_alloc_raw()` ran `mem_reclaim(32)` (up
  to 200k PTE visits) on every page allocation while the pool was under the
  256-page watermark. Background reclaim is now throttled to one attempt per
  100 ms; `MADV_PAGEOUT` and emergency grow-failure reclaim are unchanged.
- **`sigtimedwait(NULL)`** returned `-EAGAIN` immediately instead of blocking,
  which could spin a retrying program; it now waits on the event channel.
- **Device/network polling.** Idle USB HID polling is 62.5 Hz (125 Hz for 1 s
  after input, was 125 Hz forever), idle USB audio 40 Hz, USB transfers spin
  only for the first 2 ms before sleeping, `netd` no longer polls at 500 Hz
  merely because an idle TCP connection exists, the Winsock poller runs at
  40 Hz (event-woken) instead of 100 Hz, VirtIO-snd stops silent refills, and
  media/devmgr rescans are slower.
- **Idle halt accounting.** `cpu_idle_flag` is cleared on every real context
  switch so a reschedule away from an `idle_hlt()` cannot mis-attribute later
  ticks as idle or suppress preemption.
- **GUI wakeups.** Logon/shutdown loops sleep 16 ms instead of looping on every
  4 ms tick; clock/sidebar/balloon updates repaint only their own regions; the
  sidebar skips sampling when closed; About stops waking when inactive.

Measured result in QEMU/TCG: clean idle desktop **0%** in Task Manager (samples
0/0/0) and host QEMU near 0% of one core; with e1000 NIC + USB keyboard/mouse +
Intel HDA attached, idle Task Manager shows **~2%** (previously 2–3% with
`usbd` reaching 1 s CPU time quickly; now its CPU time stays below 1 s over a
35 s idle run). Remaining idle wake sources are the 250 Hz timer, GUI's 16 ms
input-poll ceiling, usbd's 16 ms idle HID poll, and netd's 20 ms idle poll.

## Bare-metal CPU fixes (not visible in QEMU)

A physical 128 GB x86-64 machine still showed 59–92% idle CPU while QEMU idled at
0–2%. The audits identified bare-metal-only paths that QEMU did not exercise:

- **USB wait loops and HID fallback.** Hardware waits used `task_yield()` for the
  first "2 ms" while `timer_ticks()` advances only every 4 ms; when `usbd` was the
  only runnable task that spun a whole tick. An idle HID device with no interrupt
  reports ran `GET_REPORT` with a 50 ms timeout every 128 ms, so one stalled device
  could busy-spin ~40% of the CPU (two devices ~80%). Waits now pause-poll briefly
  by TSC and then sleep; `GET_REPORT` timeout is 25 ms, only one device may run it
  per poll, stale reports no longer wake the GUI, and failed xHCI port/hub retries
  back off instead of retrying every port every second.
- **Audio tick ran at 250 Hz.** `(t & 3) != 0` was always false because ticks
  advance by 4 ms, so HDA refilled every timer interrupt instead of every fourth.
  It now checks `((t / TIMER_STEP_MS) & 3)`, stops after silence, masks HDA
  interrupts before probe, bounds CORB/RIRB and VirtIO-sound drains, and measures
  its TSC CPU budget against real timer ticks.
- **PS/2 floating bus.** On a board with no i8042 (port 0x64 reads 0xFF),
  `mouse_init` still marked PS/2 ready and `ps2_service()` looped 256 times in
  every timer tick (~512 port reads/tick). PS/2 init and polling are now skipped
  when no controller is present and the service loop is capped.
- **APIC/IOAPIC firmware leftovers.** Firmware can leave local APIC timer/thermal/
  performance LVT sources or IOAPIC redirection entries unmasked, injecting extra
  vectors the kernel mistook for PIC IRQ0–15. All are masked/stopped at boot.
  The APIC timer fallback now calibrates against PIT channel 2/channel 0, validates
  the observed IRQ0 rate, and closed-loop checks 250 Hz; SMP APs get dense worker
  slots so a missing AP cannot leave `smp_run` spinning forever. Spurious
  IRQ7/IRQ15 EOI ordering is fixed.
- **Real NIC paths.** e1000 now disables legacy INTx through `pci_enable`, reads
  ICR to clear latched causes, and uses full DMA addresses (the old 32-bit casts
  broke on >4 GiB RAM). `netd` fast-polls only after TX (not real-LAN RX
  broadcasts), `net_rx` drops non-ARP/IPv4 frames before stack work, and event
  wakeups happen only when a handler actually ran.
- **High-RAM heap and high-resolution GUI.** `kmalloc` scanned from `heap_first`
  whenever the heap crossed 4 GiB; it now uses a low-memory next-fit cursor for
  DMA and a whole-heap rover fallback. GUI damage is a list of disjoint rectangles
  instead of one bounding box, sidebar/taskbar/desktop painting is clipped, and
  blur uses fixed-point reciprocal math.
- **Win32/Linux layers ruled out.** An idle desktop has 7 baseline tasks (no Win32
  `.exe`, Winsock poller, DirectSound mixer or Linux thread); neither subsystem
  registers a timer hook or background task, so they cannot explain the 59–92%
  idle reading.

## Swap and page reclaim (64-bit Linux layer)

The Linux address-space layer (`rust/src/kernel/lx/mem.rs`) now reclaims private pages under
memory pressure and supports swap:

- **Clock/A-bit reclaim.** Resident private PTEs have hardware accessed (`PTE_A`) and dirty
  (`PTE_D`) tracking. Clean page-table pages (`PTE_A` set) get a second chance; `PTE_A` is
  cleared and they are revisited on the next scan. Clean file-backed private pages are
  dropped and reload from their file on the next fault; all-zero anonymous pages are dropped
  and zero-fill on fault.
- **Compressed RAM swap.** Other private pages are compressed with a small bounds-checked
  LZ77 page codec (`rust/src/swap.rs`, max 3 KiB compressed page) into a zram-like
  `SwapCache` (256 MiB compressed budget). Non-present PTEs encode the swap slot in the
  address bits with `PTE_SWAP`; swap-in restores the page and frees the slot. The codec and
  cache are host-tested (`cargo test ... swap::`, 16 checks: round trips, ratios,
  incompressible rejection, malformed input, slot reuse and limits).
- **Optional disk swap partition.** `src/kernel/swapdisk.c` lazily finds a Linux swap
  partition (MBR type `0x82`, or GPT with the Linux-swap GUID / a type name containing
  "swap") whose first 4 KiB page ends in `SWAPSPACE2`. It never writes during probing and
  ignores unrecognised partitions. When present, swapped pages use raw 4 KiB slots after the
  header page; disk I/O briefly services interrupts while keeping task preemption off so block
  driver timeouts use the real timer.
- **Pressure trigger.** The Linux page pool triggers reclaim when free pages fall below a
  256-page watermark or a pool growth fails, retrying with a scan cap of 200k PTEs per call
  and a recursion guard. `MADV_PAGEOUT` forces reclaim of a range.
- **Memory APIs.** `mincore` reports residency; `mlock`/`munlock`/`mlock2` set `VMF_LOCK`
  (reclaim skips locked VMAs) and `mlock` faults pages in; `madvise` handles `DONTNEED`,
  `FREE`, `WILLNEED` and `PAGEOUT`; `sysinfo` fills `totalswap`/`freeswap`;
  `/proc/meminfo` reports `SwapTotal`, `SwapFree`, `SwapCached`; `/proc/swaps` lists
  `/dev/zram0` and any disk swap partition.
- **Remaining limits.** Shared `MAP_SHARED`/shm objects are not swapped, `mlockall` and
  `munlockall` are accepted as no-ops, and there is no VFS swap *file* (the VFS keeps whole
  files in RAM). Swap-in of a disk page relies on the block driver's polled I/O.
