/* TEST BUILD ONLY: when Android does not come up, write what is stuck to the log and restart warm. */
#include <linux/kthread.h>
#include <linux/delay.h>
#include <linux/reboot.h>
#include <linux/sched/signal.h>
#include <linux/sched/debug.h>
#include <linux/sched/task.h>
#include <linux/ktime.h>
#include <linux/font.h>
#include <linux/kmsg_dump.h>
#include <linux/mm.h>
#include <linux/of.h>
#include <linux/of_address.h>
#include <linux/io.h>
#include <linux/kdebug.h>
#include <linux/panic_notifier.h>
#include <linux/ptrace.h>
#include <linux/vmalloc.h>
#include <linux/hrtimer.h>
#include <linux/smp.h>
#include <linux/moduleparam.h>
#include <linux/arm-smccc.h>
#include <linux/console.h>
#include <linux/kprobes.h>
#include <uapi/linux/psci.h>

/* The bootloader's screen memory: four pages of 1280 x 2784, 32 bit; the panel shows 1268 x 2756. */
#define KF_STRIDE 1280
#define KF_LINES 2784
#define KF_PAGES 4
#define KF_SIZE (KF_STRIDE * KF_LINES * 4 * KF_PAGES)
#define KF_COLS 77
#define KF_ROWS 83
#define KF_X 18
#define KF_Y 60
#define KF_LOG (512 * 1024)
#define KF_TOP 30
#define KF_HOLD (96 * 1024)
#define KF_END 125

struct kf_tag { u64 base; u32 lcm; u32 fps; u32 vram; };
static u32 *kf_mem, kf_row[KF_COLS * 16];
static phys_addr_t kf_pa;
static char *kf_log, *kf_hold, kf_txt[KF_ROWS][KF_COLS];
static size_t kf_hlen;

/*
 * Leave through the firmware (PSCI), like every normal restart, with "recovery" in the
 * register the reboot-mode node uses. The firmware first disarms the hardware crash dump
 * (DFD). A reset written straight to the watchdog leaves it armed: it fires, and the
 * preloader then rejects its own next stage until a power cut (all such resets of
 * v5..v8, none of the PSCI ones). The watchdog is only the fallback. A panic would let mrdump mark the boot as a crash, and this
 * phone's bootloader then stops on its crash handler until the log is gone.
 */
#define KW_WMODE 0x0
#define KW_WMODE_KEY 0x22000000
#define KW_WMODE_IRQ 0x58	/* interrupt first, auto start, dual stage: off in every normal restart of this phone */
#define KW_SWRST 0x14
#define KW_SWRST_KEY 0x1209
#define KW_MODE 0x24
#define KW_MODE_MASK 0xf
#define KW_RECOVERY 2
#define KW_REQ 0x30	/* which hardware blocks may ask the watchdog for a reset */
#define KW_REQ_KEY 0x33000000
#define KW_REQ_WANT 0x7d21e3	/* the value this phone's preloader sets; anything else is left alone */
#define KW_REQ_BUS 0x80	/* the reset seen when a bus access never completes */
#define KW_DIRTY 0x800	/* hangdet: set at boot, cleared by a clean restart; the bootloader takes it for a crash */
static void __iomem *kw_base;
static int kw_psci;		/* 1 smc, 2 hvc */
static bool tanpa_psci;		/* for the QEMU test of the fallback */
module_param(tanpa_psci, bool, 0600);
/* For the QEMU test: any write takes the console lock and keeps it. */
static int kw_console_set(const char *v, const struct kernel_param *kp)
{
	console_lock();
	return 0;
}
static const struct kernel_param_ops kw_console_ops = { .set = kw_console_set };
module_param_cb(kunci_konsol, &kw_console_ops, NULL, 0200);

static void kw_restart(const char *why)
{
	unsigned long f;
	int i;

	console_verbose();
	pr_emerg("K-HANG restart ke recovery: %s\n", why);
	if (kw_base) {
		writel((readl(kw_base + KW_MODE) & ~(KW_MODE_MASK | KW_DIRTY)) | KW_RECOVERY, kw_base + KW_MODE);
		mb();
	}
	if (kw_psci && !tanpa_psci)
		pr_emerg("K-HANG psci %d mode=%x\n", kw_psci, kw_base ? readl(kw_base + KW_MODE) : 0);
	mdelay(300);	/* the console copy in RAM is written by the printk path */
	for (i = 0; i < 100 && is_console_locked(); i++)
		mdelay(10);
	/*
	 * A dead CPU can hold the console for good, and then nothing above is in the RAM
	 * console. This path writes the log to pstore without it, then restarts through PSCI.
	 */
	if (i == 100 && !tanpa_psci) {
		pr_emerg("K-HANG konsol terkunci\n");
		emergency_restart();
	}
	local_irq_save(f);
	if (kw_psci && !tanpa_psci) {
		struct arm_smccc_res r = {};

		if (kw_psci == 1)
			arm_smccc_smc(PSCI_0_2_FN_SYSTEM_RESET, 0, 0, 0, 0, 0, 0, 0, &r);
		else
			arm_smccc_hvc(PSCI_0_2_FN_SYSTEM_RESET, 0, 0, 0, 0, 0, 0, 0, &r);
		mdelay(1000);
		pr_emerg("K-HANG psci diam %lx\n", r.a0);
	}
	if (kw_base) {
		/* With the interrupt left on, the reset key only raises a watchdog interrupt, seen as a crash. */
		writel((readl(kw_base + KW_WMODE) & ~KW_WMODE_IRQ) | KW_WMODE_KEY, kw_base + KW_WMODE);
		mb();
		for (i = 0; i < 200; i++) {
			writel(KW_SWRST_KEY, kw_base + KW_SWRST);
			mdelay(5);
		}
		pr_emerg("K-HANG wdt diam mode=%x key=%x wmode=%x\n", readl(kw_base + KW_MODE), readl(kw_base + KW_SWRST),
			 readl(kw_base + KW_WMODE));
	}
	emergency_restart();
	local_irq_restore(f);
}

/*
 * Every CPU ticks twice a second and looks at the others. One that is silent for KL_STUCK
 * is dead (interrupts off, or waiting for a register that never answers): name its task
 * and restart while the log in RAM is still good.
 */
#define KL_STUCK (5ULL * NSEC_PER_SEC)
static DEFINE_PER_CPU(struct hrtimer, kl_timer);
static u64 kl_beat[NR_CPUS];
static bool kl_on, kw_req_off;
static atomic_t kl_hit;

static void kl_report(int cpu, u64 ns)
{
	struct task_struct *p, *t;
	bool busy = false;

	console_verbose();
	pr_emerg("K-HANG CPU%d MATI %llu ms\n", cpu, ns / NSEC_PER_MSEC);
	rcu_read_lock();
	for_each_process_thread(p, t)
		if (READ_ONCE(t->on_cpu)) {
			pr_emerg("K-HANG C cpu%u %s/%s/%d\n", task_cpu(t), p->comm, t->comm, t->pid);
			busy |= task_cpu(t) == cpu;
		}
	rcu_read_unlock();
	if (!busy)
		pr_emerg("K-HANG C cpu%d idle\n", cpu);
	kw_restart("cpu mati");
}

static enum hrtimer_restart kl_fn(struct hrtimer *timer)
{
	int c, me = smp_processor_id();
	u64 now = ktime_get_mono_fast_ns(), b;

	if (!READ_ONCE(kl_on))
		return HRTIMER_NORESTART;
	WRITE_ONCE(kl_beat[me], now);
	for_each_possible_cpu(c) {
		b = READ_ONCE(kl_beat[c]);
		if (c == me || !b)
			continue;
		if (!cpu_online(c))
			WRITE_ONCE(kl_beat[c], 0);
		else if (now > b && now - b > KL_STUCK && !atomic_xchg(&kl_hit, 1))
			kl_report(c, now - b);
	}
	hrtimer_forward_now(timer, ms_to_ktime(500));
	return HRTIMER_RESTART;
}

static void kl_start(void *unused)
{
	struct hrtimer *t = this_cpu_ptr(&kl_timer);

	hrtimer_setup(t, kl_fn, CLOCK_MONOTONIC, HRTIMER_MODE_REL_PINNED);
	hrtimer_start(t, ms_to_ktime(500), HRTIMER_MODE_REL_PINNED);
}

static void kl_init(void)
{
	u32 v = kw_base ? readl(kw_base + KW_REQ) : 0;
	int c;

	if ((v & 0xffffff) == KW_REQ_WANT) {
		writel((KW_REQ_WANT & ~KW_REQ_BUS) | KW_REQ_KEY, kw_base + KW_REQ);
		kw_req_off = true;
	}
	pr_emerg("K-HANG req %x -> %x\n", v, kw_base ? readl(kw_base + KW_REQ) : 0);
	WRITE_ONCE(kl_on, true);
	for_each_online_cpu(c)
		smp_call_function_single(c, kl_start, NULL, 1);
}

static void kl_exit(void)
{
	WRITE_ONCE(kl_on, false);
	if (kw_req_off)
		writel(KW_REQ_WANT | KW_REQ_KEY, kw_base + KW_REQ);
	kw_req_off = false;
}

/* For the QEMU test: echo N > /sys/module/tinysys_scmi/parameters/macet_cpu kills CPU N. */
static void kl_spin(void *unused)
{
	for (;;)
		cpu_relax();
}

static int kl_kill(const char *val, const struct kernel_param *kp)
{
	int c, r = kstrtoint(val, 0, &c);

	return r ? r : c < 0 || c >= nr_cpu_ids ? -EINVAL : smp_call_function_single(c, kl_spin, NULL, 0);
}
static const struct kernel_param_ops kl_kill_ops = { .set = kl_kill };
module_param_cb(macet_cpu, &kl_kill_ops, NULL, 0200);

static int kw_panic(struct notifier_block *nb, unsigned long ev, void *msg)
{
	kw_restart("panic");
	return NOTIFY_DONE;
}

static int kw_die(struct notifier_block *nb, unsigned long ev, void *ptr)
{
	struct die_args *a = ptr;
	int i;

	if (ev != DIE_OOPS || !a->regs)
		return NOTIFY_DONE;
	pr_emerg("K-HANG OOPS cpu%d %s/%d pc %pS lr %pS\n", raw_smp_processor_id(), current->comm, current->pid,
		 (void *)a->regs->pc, (void *)a->regs->regs[30]);
	for (i = 0; i < 30; i += 3)
		pr_emerg("x%-2d %016llx %016llx %016llx\n", i, a->regs->regs[i], a->regs->regs[i + 1], a->regs->regs[i + 2]);
	dump_stack();
	kw_restart("oops");
	return NOTIFY_DONE;
}

static struct notifier_block kw_panic_nb = { .notifier_call = kw_panic, .priority = INT_MAX };
static struct notifier_block kw_die_nb = { .notifier_call = kw_die, .priority = INT_MAX };

static void kw_init(void)
{
	struct device_node *np = of_find_compatible_node(NULL, NULL, "mediatek,mt6899-wdt");

	const char *m;

	kw_base = np ? of_iomap(np, 0) : NULL;
	of_node_put(np);
	np = of_find_node_by_path("/psci");
	if (np && !of_property_read_string(np, "method", &m))
		kw_psci = !strcmp(m, "smc") ? 1 : !strcmp(m, "hvc") ? 2 : 0;
	of_node_put(np);
	atomic_notifier_chain_register(&panic_notifier_list, &kw_panic_nb);
	register_die_notifier(&kw_die_nb);
	pr_emerg("K-HANG wdt %s psci %d\n", kw_base ? "siap" : "tidak ada", kw_psci);
	kl_init();
}

static void kw_exit(void)
{
	kl_exit();
	unregister_die_notifier(&kw_die_nb);
	atomic_notifier_chain_unregister(&panic_notifier_list, &kw_panic_nb);
}

static void kf_init(void)
{
	struct device_node *np = of_find_node_by_path("/chosen");
	const struct kf_tag *t;
	struct page **pg;
	int i, n = KF_SIZE >> PAGE_SHIFT;

	t = np ? of_get_property(np, "atag,videolfb", &i) : NULL;
	if (!t || i < 20 || t->vram != KF_SIZE || !t->base || !PAGE_ALIGNED(t->base)) {
		pr_emerg("K-HANG layar tidak dikenal\n");
		goto out;
	}
	kf_pa = t->base;
	for (i = 0; i < n; i++)
		if (!pfn_valid(PHYS_PFN(kf_pa) + i) || !PageReserved(pfn_to_page(PHYS_PFN(kf_pa) + i))) {
			pr_emerg("K-HANG memori layar tidak dicadangkan\n");
			goto out;
		}
	pg = kvmalloc_array(n, sizeof(*pg), GFP_KERNEL);
	kf_log = vmalloc(KF_LOG);
	kf_hold = vmalloc(KF_HOLD);
	if (pg && kf_log && kf_hold) {
		for (i = 0; i < n; i++)
			pg[i] = pfn_to_page(PHYS_PFN(kf_pa) + i);
		kf_mem = vmap(pg, n, VM_MAP, pgprot_writecombine(PAGE_KERNEL));
	}
	kvfree(pg);
	pr_emerg("K-HANG layar %s\n", kf_mem ? "siap" : "gagal");
out:
	of_node_put(np);
}

/* Newest lines of the log, wrapped, filling rows [from, to) from the bottom up. */
static void kf_fill(size_t len, int from, int to, bool init_only)
{
	size_t end = len;

	while (to > from && end) {
		size_t b = end, n, k, i;

		if (kf_log[end - 1] == '\n') {
			end--;
			continue;
		}
		while (b && kf_log[b - 1] != '\n')
			b--;
		n = end - b;
		if (!strnstr(kf_log + b, "[wdtk]", n) && !strnstr(kf_log + b, "K-HANG P", n) &&
		    (!init_only || strnstr(kf_log + b, "[    T1]", min_t(size_t, n, 40)))) {
			k = DIV_ROUND_UP(n, KF_COLS);
			for (i = 0; i < n; i++) {
				int r = to - (int)k + (int)(i / KF_COLS);

				if (r >= from)
					kf_txt[r][i % KF_COLS] = kf_log[b + i];
			}
			to -= k;
		}
		end = b;
	}
}

/* Keep what this thread just wrote (the stuck tasks), without timestamps and the parts every stack shares. */
static void kf_keep(void)
{
	static const char *const drop[] = { "Call trace:", "__switch_to", "__schedule+", " schedule+", "el0t_64", "el0_svc",
					    "do_el0_svc", "invoke_syscall", "K-HANG P", "ret_from_fork", " kthread+" };
	struct kmsg_dump_iter it;
	char tag[16];
	size_t len = 0, a, b, n = 0;
	int pass, i, tl = scnprintf(tag, sizeof(tag), "T%d] ", current->pid);

	if (!kf_mem)
		return;
	kmsg_dump_rewind(&it);
	kmsg_dump_get_buffer(&it, false, kf_log, KF_LOG, &len);
	for (pass = 0; pass < 2; pass++) {
		for (a = 0; a < len; a = b + 1) {
			char *t, *e;
			bool skip = false;

			for (b = a; b < len && kf_log[b] != '\n'; b++)
				;
			t = strnstr(kf_log + a, tag, min_t(size_t, b - a, 40));
			if (!t)
				continue;
			t += tl;
			e = kf_log + b;
			if (!pass && strnstr(t, " mulai uptime", e - t))
				n = 0;
			if (pass) {
				/* Names of all user processes, on shared rows at the end. */
				if (!strnstr(t, "K-HANG P", e - t))
					continue;
				while (e > t && e[-1] != ' ')
					e--;
				t = e;
				e = kf_log + b;
			}
			for (i = 0; !pass && i < ARRAY_SIZE(drop) && !skip; i++)
				skip = strnstr(t, drop[i], e - t);
			if (skip || n + (e - t) + 1 >= KF_HOLD)
				continue;
			memcpy(kf_hold + n, t, e - t);
			n += e - t;
			kf_hold[n++] = pass ? ' ' : '\n';
		}
	}
	kf_hlen = n;
}

/* Lay the kept text out from row "first"; returns how many rows it has in all. */
static int kf_page(int first)
{
	int row = 0, col = 0;
	size_t i;

	for (i = 0; i < kf_hlen; i++) {
		char c = kf_hold[i];

		if (c != '\n') {
			if (row >= first && row < first + KF_ROWS - 1)
				kf_txt[row - first + 1][col] = c;
			col++;
		}
		if (c == '\n' || col == KF_COLS) {
			if (c != '\n' && i + 1 < kf_hlen && kf_hold[i + 1] == '\n')
				i++;
			row++;
			col = 0;
		}
	}
	return row + !!col;
}

static void kf_draw(int left)
{
	const u8 *font = font_vga_8x16.data;
	struct kmsg_dump_iter it;
	size_t len = 0;
	int r, y, c, x, p;

	if (!kf_mem)
		return;
	for (x = 0; x < KF_SIZE >> PAGE_SHIFT; x++)
		if (!PageReserved(pfn_to_page(PHYS_PFN(kf_pa) + x)))
			return;
	memset(kf_txt, ' ', sizeof(kf_txt));
	if (kf_hlen) {
		int pages = max(1, DIV_ROUND_UP(kf_page(INT_MAX / 2), KF_ROWS - 1));
		int pg = (KF_END - left) / 8 % pages;

		scnprintf(kf_txt[0], KF_COLS, "    UJI 7.3v2 MACET  hal %d/%d         up %llds restart %ds",
			  pg + 1, pages, ktime_get_boottime_seconds(), left);
		kf_page(pg * (KF_ROWS - 1));
	} else {
		kmsg_dump_rewind(&it);
		kmsg_dump_get_buffer(&it, false, kf_log, KF_LOG, &len);
		scnprintf(kf_txt[0], KF_COLS, "    UJI 7.3v2  INIT                  up %llds restart %ds",
			  ktime_get_boottime_seconds(), left);
		kf_fill(len, 1, KF_TOP, true);
		memset(kf_txt[KF_TOP], '-', KF_COLS);
		kf_fill(len, KF_TOP + 1, KF_ROWS, false);
	}
	for (r = 0; r < KF_ROWS; r++) {
		u32 fg = !r ? 0xffffff00 : !kf_hlen && r < KF_TOP ? 0xff80ff80 : 0xffffffff;

		for (y = 0; y < 16; y++) {
			for (c = 0; c < KF_COLS; c++) {
				u8 g = font[(u8)kf_txt[r][c] * 16 + y];

				for (x = 0; x < 16; x++)
					kf_row[c * 16 + x] = (g << (x / 2)) & 0x80 ? fg : 0xff000000;
			}
			for (p = 0; p < KF_PAGES; p++) {
				u32 *d = kf_mem + (p * KF_LINES + KF_Y + r * 32 + y * 2) * KF_STRIDE + KF_X;

				memcpy(d, kf_row, sizeof(kf_row));
				memcpy(d + KF_STRIDE, kf_row, sizeof(kf_row));
			}
		}
		cond_resched();
	}
	wmb();
}

static bool kone_has(const char *const *names, int n)
{
	struct task_struct *p;
	bool hit = false;
	int i;

	rcu_read_lock();
	for_each_process(p) {
		for (i = 0; i < n && !hit; i++)
			hit = !strncmp(p->comm, names[i], TASK_COMM_LEN - 1);
		if (hit)
			break;
	}
	rcu_read_unlock();
	return hit;
}

/* Recovery, fastbootd and charging must never be interrupted; systemui means Android is up. */
static bool kone_skip(void)
{
	static const char *const ok[] = { "recovery", "fastbootd", "minadbd", "charger", "ndroid.systemui" };

	return kone_has(ok, ARRAY_SIZE(ok));
}

/* 0: init, 1: the helpers init waits for, 2: anything blocked in the kernel, 3: not of interest. */
static int kone_class(struct task_struct *p, struct task_struct *t)
{
	static const char *const boot[] = { "init", "ueventd", "modprobe", "insmod", "apexd", "vold", "vdc", "linkerconfig",
					    "keystore2", "servicemanager", "hwservicemanage", "sh", "toybox", "toolbox", "fsck",
					    "e2fsck", "bpfloader", "surfaceflinger", "zygote", "ksud" };
	unsigned int st = READ_ONCE(t->__state);
	int i;

	if (p->pid == 1)
		return 0;
	for (i = 0; p->mm && i < ARRAY_SIZE(boot); i++)
		if (!strncmp(p->comm, boot[i], strlen(boot[i])) && (t == p || (st & TASK_UNINTERRUPTIBLE)))
			return 1;
	return (st & TASK_UNINTERRUPTIBLE) && !(st & TASK_NOLOAD) ? 2 : 3;
}

static void kone_dump(int round)
{
	struct task_struct *p, *t;
	int shown = 0, busy = 0, c;

	console_verbose();
	pr_emerg("K-HANG %d mulai uptime=%llds\n", round, ktime_get_boottime_seconds());
	rcu_read_lock();
	for_each_process(p)
		if (p->mm)
			pr_emerg("K-HANG P %d %d %c %s\n", p->pid, task_ppid_nr(p), task_state_to_char(p), p->comm);
	/* Who holds the CPUs, and what the RCU threads wait for. */
	for_each_process_thread(p, t) {
		if (t == current || busy >= 40 ||
		    (READ_ONCE(t->__state) != TASK_RUNNING && strncmp(t->comm, "rcu", 3)))
			continue;
		pr_emerg("K-HANG R %s/%s cpu%u jalan=%d\n", p->comm, t->comm, task_cpu(t), READ_ONCE(t->on_cpu));
		sched_show_task(t);
		busy++;
	}
	for (c = 0; c < 3; c++)
		for_each_process_thread(p, t) {
			if (kone_class(p, t) != c || shown >= 80)
				continue;
			pr_emerg("K-HANG S %s/%s\n", p->comm, t->comm);
			sched_show_task(t);
			shown++;
		}
	rcu_read_unlock();
	pr_emerg("K-HANG %d selesai stack=%d\n", round, shown);
}

/*
 * prng_seeder opens /dev/hw_random once and hangs for good when ueventd has not made it yet;
 * every process that needs random numbers then hangs too. Log when the node appears, and let
 * init start a seeder that came too early again.
 */
static u64 kr_node, kr_last;
static int kr_count;

static int kr_mknod(struct kprobe *p, struct pt_regs *regs)
{
	u64 now = ktime_get_boottime_ns();

	WRITE_ONCE(kr_last, now);
	kr_count++;
	if ((u32)regs->regs[4] == MKDEV(10, 183)) {
		pr_emerg("K-HANG node hw_random oleh %s/%d urutan %d\n", current->comm, current->pid, kr_count);
		WRITE_ONCE(kr_node, now);
	}
	return 0;
}
static struct kprobe kr_probe = { .symbol_name = "vfs_mknod", .pre_handler = kr_mknod };
static bool kr_on;

static void kr_check(void)
{
	static bool done;
	struct task_struct *p;
	u64 node = READ_ONCE(kr_node);

	if (done || !node || ktime_get_boottime_ns() - node < NSEC_PER_SEC / 2)
		return;
	rcu_read_lock();
	for_each_process(p) {
		if (strcmp(p->comm, "prng_seeder"))
			continue;
		done = true;
		pr_emerg("K-HANG prng_seeder/%d mulai %llu node %llu mknod %d terakhir %llu\n", p->pid, p->start_boottime / NSEC_PER_USEC,
			 node / NSEC_PER_USEC, kr_count, READ_ONCE(kr_last) / NSEC_PER_USEC);
		if (p->start_boottime < node) {
			pr_emerg("K-HANG prng_seeder terlalu cepat, diulang\n");
			send_sig(SIGKILL, p, 1);
		}
	}
	rcu_read_unlock();
}

static void kr_exit(void)
{
	if (kr_on)
		unregister_kprobe(&kr_probe);
	kr_on = false;
}

static int kone_hang_fn(void *unused)
{
	int i;

	i = register_kprobe(&kr_probe);
	kr_on = !i;
	pr_emerg("K-HANG kprobe %d\n", i);

	kf_init();
	for (i = 0; i < KF_END; i++) {
		kr_check();
		if (kone_skip()) {
			kr_exit();
			kw_exit();
			pr_emerg("K-HANG tidak aktif\n");
			return 0;
		}
		kf_draw(KF_END - i);
		if (i == 45 || i == 110) {
			kone_dump(i == 45 ? 1 : 2);
			kf_keep();
		}
		ssleep(1);
	}
	if (kone_skip()) {
		kr_exit();
		kw_exit();
		return 0;
	}
	kw_restart("macet");
	return 0;
}

void kone_hang_start(void);
void kone_hang_start(void)
{
	struct task_struct *k;

	kw_init();
	k = kthread_run(kone_hang_fn, NULL, "kone_hang");

	pr_emerg("K-HANG siap %d\n", (int)PTR_ERR_OR_ZERO(k));
}
