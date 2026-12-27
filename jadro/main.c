/* Kicia - kolejność uruchamiania jądra. */
#include "fs.h"
extern bool console_on_screen, console_quiet;
extern void hwcap_init(void), timer_start(void);
bool have_screen;

static void init_thread(void *arg)
{
	/* Od tej pory jesteśmy zwykłym zadaniem, które za chwilę stanie się programem nr 1. */
	char path[128] = "/init", v[8];
	static char tz[64] = "TZ=", *envp[] = { "HOME=/", "TERM=linux", "PATH=/sbin:/bin:/usr/sbin:/usr/bin", NULL, NULL };
	vfs_init();
	pmm_free_initrd();
	tty_init();
	if (have_screen) {
		for (int i = 0; i < NR_VT; i++) tty_set_size(tty_vt(i), screen_rows, screen_cols, screen_width, screen_height);
		keyboard_init(); screen_dev_init();
	}
	uart_irq_enable();
	rescue_ready = true;
	printk("Pamięć: %lu MB, wolne %lu MB\n", ram_size >> 20, free_pages_count >> 8);
	if (cmdline_get("init", v, 0)) cmdline_get("init", path, sizeof(path));
	char *argv[] = { path, NULL };
	struct task *t = current;
	t->files = files_new();
	t->fs = fs_new();
	int fd;
	struct file *f = file_open("/dev/console", O_RDWR | O_NOCTTY, 0);
	if (IS_ERR(f)) panic("nie mogę otworzyć /dev/console (%ld)", PTR_ERR(f));
	for (fd = 0; fd < 3; fd++) fd_install(get_file(f), false);
	fput(f);
	printk("Uruchamiam %s\n", path);
	if (cmdline_get("cicho", v, sizeof(v))) console_quiet = true;
	if (cmdline_get("TZ", tz + 3, sizeof(tz) - 3)) envp[3] = tz;		/* strefa czasowa */
	int e = do_execve(path, argv, envp);
	if (e) panic("nie mogę uruchomić %s (błąd %d)", path, -e);
}

void __noreturn kmain(void *dtb_pa_)
{
	char v[8];
	sched_init();
	uart_init();
	dtb_parse(__va(dtb_pa_));
	pmm_init();
	paging_init();
	timer_init();
	random_init();
	hwcap_init();
	irq_init();
	timer_start();
	printk("%s %s \"%s\", procesor %s\n", KERNEL_NAME, KERNEL_RELEASE, KERNEL_CODENAME,
		(read_sysreg(midr_el1) >> 24 & 255) == 0x61 ? "Apple" : "ARM");
	if (!cmdline_get("bez-ekranu", v, sizeof(v)) && screen_init()) { screen_console_init(); have_screen = console_on_screen = true; }
	if (cmdline_get("test-awarii", v, sizeof(v))) *(volatile int *)0xdead0000UL = 1;
	struct task *t = kthread_create(init_thread, NULL, "init");
	BUG_ON(!t || t->tid != 1);
	idle_loop();
}
