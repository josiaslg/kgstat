/*
 * kgstat - interactive per-disk I/O statistics for illumos/OmniOS
 *
 * A gstat(8)-inspired curses tool built on libkstat (kstat_io_t, class
 * "disk").  Shows raw physical devices only (sd/blkdev/cmdk instances),
 * bandwidth in Gbit/s (to align with disk link speeds: SATA 6Gb,
 * SAS 12Gb, NVMe lane speeds), busy%% with a live 0-100%% colored bar,
 * average queue depth, service latency and queue-wait latency in ms.
 *
 * Metrics (Little's law, same math as iostat -xn):
 *   busy%%  = delta(rtime)    / delta(snaptime) * 100
 *   actv   = delta(rlentime) / delta(snaptime)        (avg ops in service)
 *   queue  = delta(wlentime) / delta(snaptime)        (avg ops waiting)
 *   asvc_t = delta(rlentime) / delta(ops)  [ns -> ms] (service latency)
 *   wsvc_t = delta(wlentime) / delta(ops)  [ns -> ms] (queue latency)
 *
 * Note: kstat_io_t does not split latency by read/write (unlike
 * FreeBSD's devstat).  asvc_t/wsvc_t are combined.  Per-direction
 * latency on illumos requires DTrace (io provider).
 *
 * Build (OmniOS):
 *   pkg install developer/gcc14 system/header
 *   gcc -O2 -o kgstat kgstat.c -lkstat -lcurses -lgen
 *
 * Keys:
 *   q  quit          <  halve interval     >  double interval
 *   f  set regex filter (device name)      F  clear filter
 *   a  toggle "active only" (hide idle disks)
 *   z  toggle zfs pool aggregate rows
 *
 * Usage: kgstat [-a] [-z] [-f regex] [-I interval]
 *   interval accepts suffix s/ms/us, default 1s (e.g. -I 500ms)
 *
 * 2026-06-12 0.1
 * josiaslg@bsd.com.br
 *
 */

#include <sys/types.h>
#include <sys/stat.h>
#include <kstat.h>
#include <dirent.h>
#include <ctype.h>
#include <curses.h>
#include <regex.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>
#include <errno.h>
#include <err.h>
#include <signal.h>
#include <time.h>

#define MAXDISKS   512
#define FILTER_LEN 100
#define MAX_I      60000000L   /* interval ceiling: 60s */

static volatile sig_atomic_t got_sig = 0;

static void
sig_handler(int sig)
{
	(void) sig;
	got_sig = 1;
}

/* sleep that survives EINVAL-on->=1s usleep() implementations */
static void
sleep_us(long us)
{
	struct timespec ts;

	ts.tv_sec = us / 1000000L;
	ts.tv_nsec = (us % 1000000L) * 1000L;
	(void) nanosleep(&ts, NULL);
}

typedef struct disksnap {
	char       key[KSTAT_STRLEN * 2];  /* module + instance + name */
	char       name[KSTAT_STRLEN];
	kstat_io_t io;
	hrtime_t   snaptime;
	hrtime_t   crtime;       /* ks_crtime: detects device replacement */
	int        seen;
} disksnap_t;

static disksnap_t prev[MAXDISKS];
static int nprev = 0;

/*
 * Name resolution: map kstat name (sd0, blkdev2...) to the /dev/dsk
 * cXtYdZ name, the same correlation iostat -n shows.  Built by joining
 * /etc/path_to_inst (physical path -> driver+instance) with the
 * /dev/dsk symlinks (cXtYdZ -> physical path).  No libdevinfo needed.
 */
#define PTI_PATHLEN 1024
#define MAXMAP      1024

typedef struct nmap {
	char drvinst[KSTAT_STRLEN + 16];   /* e.g. "sd0"      */
	char ctd[64];                      /* e.g. "c0t0d0"   */
} nmap_t;

static nmap_t nmap[MAXMAP];
static int nmap_n = 0;

typedef struct p2i {
	char path[PTI_PATHLEN];
	char drvinst[KSTAT_STRLEN + 16];
} p2i_t;

static const char *
lookup_ctd(const char *drvinst)
{
	int i;

	for (i = 0; i < nmap_n; i++)
		if (strcmp(nmap[i].drvinst, drvinst) == 0)
			return (nmap[i].ctd);
	return (NULL);
}

static void
resolve_names(void)
{
	FILE *fp;
	DIR *d;
	struct dirent *de;
	p2i_t *p2i;
	int np = 0, npmax = 8192;  /* path_to_inst keeps history; be roomy */
	char line[PTI_PATHLEN * 2], path[PTI_PATHLEN], drv[KSTAT_STRLEN];
	char lnk[PTI_PATHLEN], tgt[PTI_PATHLEN], base[64];
	char *s, *colon;
	ssize_t n;
	int inst, i, len;

	nmap_n = 0;

	p2i = calloc(npmax, sizeof (p2i_t));
	if (p2i == NULL)
		return;

	/* 1: physical path -> driver+instance */
	if ((fp = fopen("/etc/path_to_inst", "r")) == NULL) {
		free(p2i);
		return;
	}
	while (fgets(line, sizeof (line), fp) != NULL && np < npmax) {
		if (line[0] == '#')
			continue;
		if (sscanf(line, " \"%1023[^\"]\" %d \"%30[^\"]\"",
		    path, &inst, drv) != 3)
			continue;
		(void) strlcpy(p2i[np].path, path, sizeof (p2i[np].path));
		(void) snprintf(p2i[np].drvinst, sizeof (p2i[np].drvinst),
		    "%s%d", drv, inst);
		np++;
	}
	(void) fclose(fp);

	/* 2: /dev/dsk symlink cXtYdZ[sN|pN] -> physical path */
	if ((d = opendir("/dev/dsk")) == NULL) {
		free(p2i);
		return;
	}
	while ((de = readdir(d)) != NULL && nmap_n < MAXMAP) {
		if (de->d_name[0] != 'c' ||
		    !isdigit((unsigned char)de->d_name[1]))
			continue;

		/* strip trailing slice/partition suffix (s2, p0, ...) */
		(void) strlcpy(base, de->d_name, sizeof (base));
		len = (int)strlen(base);
		i = len;
		while (i > 0 && isdigit((unsigned char)base[i - 1]))
			i--;
		if (i > 1 && i < len &&
		    (base[i - 1] == 's' || base[i - 1] == 'p'))
			base[i - 1] = '\0';

		/* already mapped this base disk? */
		for (i = 0; i < nmap_n; i++)
			if (strcmp(nmap[i].ctd, base) == 0)
				break;
		if (i < nmap_n)
			continue;

		(void) snprintf(lnk, sizeof (lnk), "/dev/dsk/%s",
		    de->d_name);
		n = readlink(lnk, tgt, sizeof (tgt) - 1);
		if (n <= 0)
			continue;
		tgt[n] = '\0';

		/* ../../devices/pci@0,0/...sd@0,0:a -> /pci@0,0/...sd@0,0 */
		s = strstr(tgt, "/devices/");
		if (s == NULL)
			continue;
		s += strlen("/devices");
		colon = strrchr(s, ':');
		if (colon != NULL)
			*colon = '\0';

		for (i = 0; i < np; i++) {
			if (strcmp(p2i[i].path, s) == 0) {
				(void) strlcpy(nmap[nmap_n].drvinst,
				    p2i[i].drvinst,
				    sizeof (nmap[nmap_n].drvinst));
				(void) strlcpy(nmap[nmap_n].ctd, base,
				    sizeof (nmap[nmap_n].ctd));
				nmap_n++;
				break;
			}
		}
	}
	(void) closedir(d);
	free(p2i);
}

static int  flag_a = 0;                 /* hide idle disks            */
static int  flag_z = 1;                 /* 1 = show zfs pool rows     */
static long flag_I = 1000000;           /* interval, microseconds     */
static char f_s[FILTER_LEN] = "";       /* filter string              */
static regex_t f_re;
static int  have_filter = 0;

static disksnap_t *
find_prev(const char *key)
{
	int i;

	for (i = 0; i < nprev; i++)
		if (strcmp(prev[i].key, key) == 0)
			return (&prev[i]);
	return (NULL);
}

static disksnap_t *
add_prev(const char *key)
{
	if (nprev >= MAXDISKS)
		return (NULL);
	(void) strlcpy(prev[nprev].key, key, sizeof (prev[nprev].key));
	prev[nprev].seen = 0;
	return (&prev[nprev++]);
}

static void
usage(void)
{
	(void) fprintf(stderr,
	    "usage: kgstat [-a] [-z] [-f regex] [-I interval[s|ms|us]]\n");
	exit(64);
}

static long
parse_interval(const char *arg)
{
	char *p = NULL;
	long v;

	errno = 0;
	v = strtol(arg, &p, 0);
	if (p == arg || errno != 0 || v <= 0)
		errx(1, "invalid argument to -I");
	if (strcmp(p, "s") == 0)
		v *= 1000000;
	else if (strcmp(p, "ms") == 0)
		v *= 1000;
	else if (strcmp(p, "us") != 0 && *p != '\0')
		errx(1, "invalid interval suffix (use s, ms or us)");
	return (v);
}

/* draw a 0-100%% bar of given width, colored by load */
static void
draw_busy_bar(double pct, int width)
{
	int fill, i, pair;

	if (pct < 0.0)
		pct = 0.0;
	if (pct > 100.0)
		pct = 100.0;
	fill = (int)((pct / 100.0) * width + 0.5);

	if (pct > 80.0)
		pair = 3;          /* red     */
	else if (pct > 50.0)
		pair = 2;          /* magenta */
	else
		pair = 1;          /* green   */

	addch('[');
	attron(COLOR_PAIR(pair));
	for (i = 0; i < fill; i++)
		addch('#');
	attroff(COLOR_PAIR(pair));
	for (; i < width; i++)
		addch(' ');
	addch(']');
}

int
main(int argc, char **argv)
{
	kstat_ctl_t *kc;
	kstat_t *ksp;
	kstat_io_t io;
	disksnap_t *dp;
	char key[KSTAT_STRLEN * 2];
	char drvinst[KSTAT_STRLEN + 16];
	const char *dn;
	char tmp_f[FILTER_LEN];
	regex_t tmp_re;
	int i, c, quit = 0;
	int maxy, maxx, cury, curx;
	short cf, cb;
	double dt, busy, actv, queue, rps, wps, rgb, wgb;
	double asvc, wsvc, ops;
	hrtime_t dhr;

	while ((c = getopt(argc, argv, "azf:I:")) != -1) {
		switch (c) {
		case 'a':
			flag_a = 1;
			break;
		case 'z':
			flag_z = 0;      /* start with pool rows hidden */
			break;
		case 'f':
			if (strlen(optarg) > sizeof (f_s) - 1)
				errx(64, "filter string too long");
			if (regcomp(&f_re, optarg, REG_EXTENDED) != 0)
				errx(64, "invalid filter regex");
			(void) strlcpy(f_s, optarg, sizeof (f_s));
			have_filter = 1;
			break;
		case 'I':
			flag_I = parse_interval(optarg);
			break;
		default:
			usage();
		}
	}
	if (argc - optind != 0)
		usage();

	if ((kc = kstat_open()) == NULL)
		err(1, "kstat_open()");

	resolve_names();

	/* prime: take the initial snapshot so the first screen has deltas */
	for (ksp = kc->kc_chain; ksp != NULL; ksp = ksp->ks_next) {
		if (ksp->ks_type != KSTAT_TYPE_IO)
			continue;
		if (strcmp(ksp->ks_class, "disk") != 0)
			continue;
		/* skip per-partition kstats (e.g. sd0,a) - raw disk only */
		if (strchr(ksp->ks_name, ',') != NULL)
			continue;
		if (kstat_read(kc, ksp, &io) == -1)
			continue;
		(void) snprintf(key, sizeof (key), "%s:%d:%s",
		    ksp->ks_module, ksp->ks_instance, ksp->ks_name);
		if ((dp = add_prev(key)) == NULL)
			break;
		(void) strlcpy(dp->name, ksp->ks_name, sizeof (dp->name));
		dp->io = io;
		dp->snaptime = ksp->ks_snaptime;
		dp->crtime = ksp->ks_crtime;
	}

	/*
	 * sigaction, not signal(): on illumos signal(3C) has SVID
	 * semantics (disposition resets to SIG_DFL on delivery), so a
	 * second Ctrl-C would kill us before endwin() restores the
	 * terminal.  sa_flags=0 also means no SA_RESTART, so nanosleep
	 * is interrupted and we exit promptly.
	 */
	{
		struct sigaction sa;

		(void) memset(&sa, 0, sizeof (sa));
		sa.sa_handler = sig_handler;
		(void) sigemptyset(&sa.sa_mask);
		sa.sa_flags = 0;
		(void) sigaction(SIGINT, &sa, NULL);
		(void) sigaction(SIGTERM, &sa, NULL);
		(void) sigaction(SIGHUP, &sa, NULL);
	}

	/* curses setup */
	initscr();
	start_color();
#ifdef NCURSES_VERSION
	use_default_colors();    /* ncurses extension; absent in SysV curses */
#endif
	pair_content(0, &cf, &cb);
	init_pair(1, COLOR_GREEN, cb);
	init_pair(2, COLOR_MAGENTA, cb);
	init_pair(3, COLOR_RED, cb);
	cbreak();
	noecho();
	nonl();
	nodelay(stdscr, 1);
	intrflush(stdscr, FALSE);
	keypad(stdscr, TRUE);

	while (!quit && !got_sig) {
		sleep_us(flag_I);
		if (got_sig)
			break;

		c = kstat_chain_update(kc);
		if (c == -1)
			err(1, "kstat_chain_update()");
		if (c > 0)                /* chain changed: new devices */
			resolve_names();

		getmaxyx(stdscr, maxy, maxx);
		move(0, 0);
		if (maxx < 95) {
			printw("kgstat: terminal too narrow "
			    "(%d cols, need >= 95)", maxx);
			clrtobot();
			refresh();
			/* still drain keys so 'q' works */
			while ((c = getch()) != ERR)
				if (c == 'q')
					quit = 1;
			continue;
		}
		printw("w: %.3fs", (double)flag_I / 1000000.0);
		if (have_filter)
			printw("  filter: %s", f_s);
		if (flag_a)
			printw("  [active only]");
		if (!flag_z)
			printw("  [no pools]");
		clrtoeol();
		printw("\n");
		printw("%-22s %6s %6s %8s %8s %5s %5s %7s %7s %6s  %s\n",
		    "device", "r/s", "w/s", "rGb/s", "wGb/s",
		    "actv", "qlen", "wsvc_ms", "asvc_ms", "%busy", "");

		for (ksp = kc->kc_chain; ksp != NULL; ksp = ksp->ks_next) {
			if (ksp->ks_type != KSTAT_TYPE_IO)
				continue;
			if (strcmp(ksp->ks_class, "disk") != 0)
				continue;
			if (strchr(ksp->ks_name, ',') != NULL)
				continue;
			/* zfs pool aggregate kstats (module "zfs") */
			if (!flag_z &&
			    strcmp(ksp->ks_module, "zfs") == 0)
				continue;

			(void) snprintf(drvinst, sizeof (drvinst), "%s%d",
			    ksp->ks_module, ksp->ks_instance);
			dn = lookup_ctd(drvinst);
			if (dn == NULL)
				dn = ksp->ks_name;

			/* filter matches either sd0-style or cXtYdZ name */
			if (have_filter &&
			    regexec(&f_re, ksp->ks_name, 0, NULL, 0) != 0 &&
			    regexec(&f_re, dn, 0, NULL, 0) != 0)
				continue;
			if (kstat_read(kc, ksp, &io) == -1)
				continue;

			(void) snprintf(key, sizeof (key), "%s:%d:%s",
			    ksp->ks_module, ksp->ks_instance, ksp->ks_name);
			dp = find_prev(key);
			if (dp == NULL) {
				/* new device appeared: store, show next pass */
				if ((dp = add_prev(key)) != NULL) {
					(void) strlcpy(dp->name, ksp->ks_name,
					    sizeof (dp->name));
					dp->io = io;
					dp->snaptime = ksp->ks_snaptime;
					dp->crtime = ksp->ks_crtime;
				}
				continue;
			}

			/*
			 * Device replaced (hot-swap reusing the same
			 * instance): kstat was recreated, counters reset.
			 * Re-baseline instead of computing garbage deltas.
			 */
			if (ksp->ks_crtime != dp->crtime) {
				dp->io = io;
				dp->snaptime = ksp->ks_snaptime;
				dp->crtime = ksp->ks_crtime;
				continue;
			}

			dhr = ksp->ks_snaptime - dp->snaptime;
			if (dhr <= 0) {
				dp->io = io;
				dp->snaptime = ksp->ks_snaptime;
				continue;
			}
			dt = (double)dhr / 1e9;

			rps  = (double)(io.reads  - dp->io.reads)  / dt;
			wps  = (double)(io.writes - dp->io.writes) / dt;
			/* bytes -> gigabit: * 8 / 1e9 */
			rgb  = (double)(io.nread    - dp->io.nread)
			    * 8.0 / 1e9 / dt;
			wgb  = (double)(io.nwritten - dp->io.nwritten)
			    * 8.0 / 1e9 / dt;
			busy  = (double)(io.rtime - dp->io.rtime)
			    / (double)dhr * 100.0;
			actv  = (double)(io.rlentime - dp->io.rlentime)
			    / (double)dhr;
			queue = (double)(io.wlentime - dp->io.wlentime)
			    / (double)dhr;

			ops = (double)((io.reads - dp->io.reads) +
			    (io.writes - dp->io.writes));
			if (ops > 0) {
				asvc = (double)(io.rlentime -
				    dp->io.rlentime) / ops / 1e6;
				wsvc = (double)(io.wlentime -
				    dp->io.wlentime) / ops / 1e6;
			} else {
				asvc = 0.0;
				wsvc = 0.0;
			}

			dp->io = io;
			dp->snaptime = ksp->ks_snaptime;

			if (flag_a && busy < 0.1 && ops == 0)
				continue;

			getyx(stdscr, cury, curx);
			if (cury >= maxy - 1)
				continue;

			printw("%-22.22s", dn);
			printw(" %6.0f %6.0f %8.3f %8.3f "
			    "%5.1f %5.1f %7.1f %7.1f ",
			    rps, wps, rgb, wgb,
			    actv, queue, wsvc, asvc);

			if (busy > 80.0)
				i = 3;
			else if (busy > 50.0)
				i = 2;
			else
				i = 1;
			attron(COLOR_PAIR(i));
			printw("%5.1f", busy > 100.0 ? 100.0 : busy);
			attroff(COLOR_PAIR(i));
			printw("  ");

			/* live 0-100%% bar, sized to remaining width */
			getyx(stdscr, cury, curx);
			i = maxx - curx - 3;
			if (i > 50)
				i = 50;
			if (i >= 10)
				draw_busy_bar(busy, i);
			clrtoeol();
			printw("\n");
		}

		clrtobot();
		refresh();

		while ((c = getch()) != ERR) {
			switch (c) {
			case '>':
				if (flag_I < MAX_I)
					flag_I *= 2;
				if (flag_I > MAX_I)
					flag_I = MAX_I;
				break;
			case '<':
				flag_I /= 2;
				if (flag_I < 100000)
					flag_I = 100000;
				break;
			case 'a':
				flag_a = !flag_a;
				break;
			case 'z':
				flag_z = !flag_z;
				break;
			case 'f': {
				char buf[FILTER_LEN];

				move(0, 0);
				clrtoeol();
				printw("Filter: ");
				refresh();
				echo();
				nodelay(stdscr, 0);
				if (wgetnstr(stdscr, buf, sizeof (buf) - 1) == OK &&
				    buf[0] != '\0') {
					(void) strlcpy(tmp_f, buf,
					    sizeof (tmp_f));
					if (regcomp(&tmp_re, tmp_f,
					    REG_EXTENDED) != 0) {
						move(0, 0);
						printw("Invalid filter");
						refresh();
						(void) sleep(1);
					} else {
						if (have_filter)
							regfree(&f_re);
						f_re = tmp_re;
						(void) strlcpy(f_s, tmp_f,
						    sizeof (f_s));
						have_filter = 1;
					}
				}
				noecho();
				nodelay(stdscr, 1);
				clear();
				break;
			}
			case 'F':
				if (have_filter) {
					regfree(&f_re);
					have_filter = 0;
					f_s[0] = '\0';
				}
				break;
			case 'q':
				quit = 1;
				break;
#ifdef KEY_RESIZE
			case KEY_RESIZE:
				clear();
				break;
#endif
			default:
				break;
			}
		}
	}

	endwin();
	(void) kstat_close(kc);
	return (0);
}
