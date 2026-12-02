/*
 * libhakios.sb.dylib: code of ours inside SpringBoard (see inject.c for how it gets there).
 *
 *   - The phone is "activated". SpringBoard asks mobileactivationd, which is not running (and
 *     could not talk to Apple anyway); without an answer it treats the device as bricked and
 *     shows the first-boot setup ("hello") instead of the lock screen.
 *   - The setup assistant is never needed, whatever the reason: nobody is going to go through
 *     it here.
 *   - SpringBoard starts a few seconds late where the kernel's boot-args say so (sb_delay=N;
 *     "xl run" does for the phone). /private/var is empty at every boot, so the applications
 *     are registered anew each time, one after another; one that is registered after
 *     SpringBoard has laid out the home screen ends up on a later page, and which one that is
 *     differs from boot to boot. On the phone that happens; under QEMU, where everything takes
 *     five times as long, it does not -- and there the delay is harmful: for a reason not yet
 *     found the window server then never takes our touch screen service for its own.
 *     (A wrapper program in the launchd job would be the obvious way to wait; launchd panics
 *     the system when a system job runs anything that is not Apple's.)
 *   - The picture SpringBoard keeps of an application that leaves the screen (for the application
 *     switcher and the next launch) is saved as JPEG or PNG, not as an ASTC texture: see
 *     snapshot_output_format().
 *   - Where CoreAnimation draws with its software renderer (QEMU; the phone without gpu=1) the
 *     "vibrant" views draw their content as it is: see plain_vibrancy().
 *   - A press of the side button that is long over is not taken for a long press (Siri) because
 *     SpringBoard was busy waking the display: see lock_long_press().
 *   - A long press on the lock screen's wallpaper does not open the poster switcher, which the
 *     window server here shows as a black screen: see poster_switcher_allowed().
 *   - Darwin notifications as a remote control, for scripts (rwtouch notify NAME):
 *       com.hakios.unlock      what the lock screen does after "swipe up to open"
 *       com.hakios.layers      write down the layers SpringBoard has on the screen: see layers()
 *       com.hakios.switcher    open the switcher of running applications: see switcher()
 *     In any other program given this library (INJECT in build.sh) only the last of them is
 *     answered, with that program's layers.
 */
#include <CoreFoundation/CoreFoundation.h>
#include <CoreGraphics/CoreGraphics.h>
#include <IOSurface/IOSurfaceRef.h>
#include <time.h>
#include <IOKit/IOKitLib.h>
#include <Block.h>
#include <dispatch/dispatch.h>
#include <pthread.h>
#include <unistd.h>
#include <dlfcn.h>
#include <dirent.h>
#include <fcntl.h>
#include <mach/mach.h>
#include <mach/mach_time.h>
#include <mach-o/dyld.h>
#include <mach-o/loader.h>
#include <notify.h>
#include <objc/message.h>
#include <objc/runtime.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <sys/sysctl.h>

/* where what is said goes: the standard error, which is the console's for SpringBoard (an application's is nowhere) */
static int say_fd = 2;

/*
 * Boot #19 lost every SpringBoard line 15 s after the ctor while the process lived on (SMP sample 1 has its main
 * thread in the run loop): something took fd 2 away. Two more sinks that nothing else holds:
 *   say_null  a /dev/null opened here, moved above fd 200. A write to it is teed by the kernel (bsd/dev/mem.c,
 *             sweet_null_tee) into the console as "|SpringBoard| text", the way backboardd's lines arrive.
 *   say_file  /private/var/tmp/sb_diag.log, appended (pull it with tools/ipados26-pull-files.sh).
 * Both are opened once, lazily, and kept above the descriptors a process opens in the ordinary way.
 */
static int say_null = -1, say_file = -1;
static pthread_once_t say_once = PTHREAD_ONCE_INIT;

static int
say_high_fd(int fd)
{
	int high;

	if (fd < 0) {
		return -1;
	}
	high = fcntl(fd, F_DUPFD_CLOEXEC, 200);
	if (high >= 0) {
		close(fd);
		return high;
	}
	return fd;
}

static void
say_open_sinks(void)
{
	say_null = say_high_fd(open("/dev/null", O_WRONLY | O_CLOEXEC));
	say_file = say_high_fd(open("/private/var/tmp/sb_diag.log", O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0644));
}

static void
say(const char *format, ...)
{
	char line[1280];
	va_list ap;
	int n;

	va_start(ap, format);
	n = vsnprintf(line, sizeof(line), format, ap);
	va_end(ap);
	if (n < 0) {
		return;
	}
	if (n > (int)sizeof(line) - 1) {
		n = sizeof(line) - 1;
	}
	if (write(say_fd, line, (size_t)n) < 0 && say_fd != 2) {
		say_fd = 2;
		(void)write(2, line, (size_t)n);
	}
	pthread_once(&say_once, say_open_sinks);
	if (say_null >= 0) {
		(void)write(say_null, line, (size_t)n);
	}
	if (say_file >= 0) {
		(void)write(say_file, line, (size_t)n);
	}
}

/*
 * Boot-arg touch_lat=1: a line for every turn of SpringBoard's main run loop -- when it woke up (a
 * touch, a timer, the display link ...), when CoreAnimation's commit of what that turn changed
 * began and when it was done (our observers just before and after its own, of order 2000000), in
 * microseconds of mach_absolute_time, as the other "tl:" lines (tools/latency.py, tools/frames.py):
 *   tl: a WOKE COMMIT DONE
 * (a commit with nothing in it takes some microseconds; one that sends changes, a good deal more)
 */
#define CA_COMMIT_ORDER 2000000
static uint64_t main_woke, commit_began;
static volatile uint64_t turn_began;    /* mach_absolute_time at the start of the turn; 0 between turns (stall_watch()) */
static uintptr_t main_stack_top, main_stack_bottom;
static mach_timebase_info_data_t timebase;

static uint64_t
now_us(void)
{
	return mach_absolute_time() * timebase.numer / timebase.denom / 1000;
}

static void
main_loop_turn(__unused CFRunLoopObserverRef observer, CFRunLoopActivity activity, void *info)
{
	if (activity == kCFRunLoopAfterWaiting) {
		main_woke = now_us();
		turn_began = mach_absolute_time();
	} else if (activity == kCFRunLoopBeforeWaiting && info == NULL) {
		commit_began = now_us();
	} else if (activity == kCFRunLoopBeforeWaiting && main_woke != 0) {
		say("tl: a %llu %llu %llu\n", main_woke, commit_began, now_us());
		main_woke = 0;
		turn_began = 0;
	}
}

/*
 * What SpringBoard's main thread is doing when a turn of its run loop takes long (with touch_lat=1): turns of 100 to 300 ms come
 * 40 to 100 ms after a finger comes down, before their commit, and that is what jerks at the start of a swipe. A thread looks every
 * 10 ms; at 25 ms into a turn, and every 50 ms after, it stops the main thread for the moment of walking its frame pointers.
 * "tl: t MS frame frame ...": an image's name and offset, its symbol if it exports one. mach_msg at the top is a wait for a service.
 */
static void
stall_say(thread_t thread, uint64_t ms)
{
	arm_thread_state64_t state;
	mach_msg_type_number_t count = ARM_THREAD_STATE64_COUNT;
	uintptr_t pcs[12];
	unsigned depth = 0;
	char line[1024];
	int at;

	if (thread_suspend(thread) != KERN_SUCCESS) {
		return;
	}
	if (thread_get_state(thread, ARM_THREAD_STATE64, (thread_state_t)&state, &count) == KERN_SUCCESS) {
		uintptr_t pc = (uintptr_t)arm_thread_state64_get_pc(state), fp = (uintptr_t)arm_thread_state64_get_fp(state);
		pcs[depth++] = pc;
		while (depth < sizeof(pcs) / sizeof(pcs[0]) && fp >= main_stack_bottom && fp + 16 <= main_stack_top && (fp & 15) == 0) {
			uintptr_t next = ((uintptr_t *)fp)[0], lr = ((uintptr_t *)fp)[1];

			if (lr == 0) {
				break;
			}
			pcs[depth++] = lr;
			if (next <= fp) {
				break;
			}
			fp = next;
		}
	}
	thread_resume(thread);
	at = snprintf(line, sizeof(line), "tl: t %llu", ms);
	for (unsigned i = 0; i < depth && at < (int)sizeof(line) - 96; i++) {
		Dl_info info;

		if (dladdr((void *)pcs[i], &info) != 0 && info.dli_fname != NULL) {
			const char *image = strrchr(info.dli_fname, '/');

			at += info.dli_sname != NULL && pcs[i] - (uintptr_t)info.dli_saddr < 0x4000 ?
			    snprintf(line + at, sizeof(line) - at, " %s", info.dli_sname) :
			    snprintf(line + at, sizeof(line) - at, " %s+%#lx", image != NULL ? image + 1 : info.dli_fname, pcs[i] - (uintptr_t)info.dli_fbase);
		} else {
			at += snprintf(line + at, sizeof(line) - at, " %#lx", pcs[i]);
		}
	}
	say("%s\n", line);
}

static void *
stall_watch(void *argument)
{
	thread_t main_thread = (thread_t)(uintptr_t)argument;
	uint64_t said_turn = 0, next_ms = 25;

	for (;;) {
		uint64_t began = turn_began;

		usleep(10000);
		if (began == 0 || began != turn_began) {
			continue;
		}
		uint64_t ms = (mach_absolute_time() - began) * timebase.numer / timebase.denom / 1000000;

		if (began != said_turn) {
			said_turn = began;
			next_ms = 25;
		}
		if (ms >= next_ms && ms < 2000) {
			stall_say(main_thread, ms);
			next_ms = ms + 50;
		}
	}
	return NULL;
}

static void
watch_main_loop(void)
{
	char args[1024] = "";
	size_t size = sizeof(args) - 1;
	const char *arg;

	if (sysctlbyname("kern.bootargs", args, &size, NULL, 0) != 0 || (arg = strstr(args, "touch_lat=1")) == NULL ||
	    (arg != args && arg[-1] != ' ')) {
		return;
	}
	mach_timebase_info(&timebase);
	{
		pthread_t watcher;

		main_stack_top = (uintptr_t)pthread_get_stackaddr_np(pthread_self());
		main_stack_bottom = main_stack_top - pthread_get_stacksize_np(pthread_self());
		if (pthread_create(&watcher, NULL, stall_watch, (void *)(uintptr_t)mach_thread_self()) == 0) {
			pthread_detach(watcher);
		}
	}
	CFRunLoopAddObserver(CFRunLoopGetMain(), CFRunLoopObserverCreate(NULL, kCFRunLoopAfterWaiting, true, LONG_MIN,
	    main_loop_turn, NULL), kCFRunLoopCommonModes);
	CFRunLoopAddObserver(CFRunLoopGetMain(), CFRunLoopObserverCreate(NULL, kCFRunLoopBeforeWaiting, true, CA_COMMIT_ORDER - 1,
	    main_loop_turn, NULL), kCFRunLoopCommonModes);
	{
		CFRunLoopObserverContext after = { .info = (void *)1 };

		CFRunLoopAddObserver(CFRunLoopGetMain(), CFRunLoopObserverCreate(NULL, kCFRunLoopBeforeWaiting, true,
		    CA_COMMIT_ORDER + 1, main_loop_turn, &after), kCFRunLoopCommonModes);
	}
}

/* ---- methods of SpringBoard's classes, replaced --------------------------------------------------- */

extern const void *_dyld_get_shared_cache_range(size_t *length);

#define CACHE_BASE 0x180000000UL                /* where the cache was built to be, before the slide */

static uintptr_t slide;

/*
 * Replace -[CLASS SELECTOR] (or +[CLASS SELECTOR]: `kind` is that first character), whose code must now
 * be at the unslid address `expected` (Darwin userland 16.5, 20F66: what a replacement does depends on what the
 * original did). Returns the original.
 * (dyld interposing of the C functions underneath does not reach calls made from inside the
 * shared cache: there one library branches straight into the other.)
 */
static bool
is_darwin25_or_newer(void)
{
	static int cached = -1;
	if (cached < 0) {
		char rel[32] = "";
		size_t sz = sizeof(rel) - 1;
		cached = (sysctlbyname("kern.osrelease", rel, &sz, NULL, 0) == 0 && atoi(rel) >= 25) ? 1 : 0;
	}
	return cached != 0;
}

static IMP
replace_method_of_kind(char kind, const char *class_name, const char *selector, uintptr_t expected, IMP replacement)
{
	Class cls = objc_getClass(class_name);
	Method method = cls == NULL ? NULL : kind == '+' ? class_getClassMethod(cls, sel_registerName(selector)) :
	    class_getInstanceMethod(cls, sel_registerName(selector));
	IMP original = method ? method_getImplementation(method) : NULL;
	uintptr_t raw_orig = (uintptr_t)original & 0x0000ffffffffffffUL;

	if (original == NULL) {
		say("hakios: %c[%s %s]: method not found; left alone\n", kind, class_name, selector);
		return NULL;
	}
	if (!is_darwin25_or_newer() && expected != 0 && raw_orig != expected + slide) {
		say("hakios: %c[%s %s]: found %#lx, expected %#lx; left alone\n", kind, class_name, selector,
		    raw_orig - slide, expected);
		return NULL;
	}
	if (is_darwin25_or_newer()) {
		say("hakios: %c[%s %s]: dynamically hooked at %#lx (OS 26+)\n", kind, class_name, selector,
		    raw_orig - slide);
	}
	method_setImplementation(method, replacement);
	return original;
}

static IMP
replace_method(const char *class_name, const char *selector, uintptr_t expected, IMP replacement)
{
	return replace_method_of_kind('-', class_name, selector, expected, replacement);
}

/*
 * -[SBLockdownManager _setupActivationState] asks MobileActivation and keeps the answer in the
 * int at +8: 2 = activated, 1 = not, 3 = unknown; it stays 0 when there is no answer.
 */
#define LOCKDOWN_STATE(manager)         (*(int *)((char *)(manager) + 8))
#define LOCKDOWN_ACTIVATED              2

static void
setup_activation_state(id self, __unused SEL selector)
{
	Ivar iv = class_getInstanceVariable(object_getClass(self), "_state");
	if (iv != NULL) {
		*(int *)((char *)self + ivar_getOffset(iv)) = LOCKDOWN_ACTIVATED;
	} else if (!is_darwin25_or_newer()) {
		LOCKDOWN_STATE(self) = LOCKDOWN_ACTIVATED;
	}
}

/* -[SBSetupManager _setSetupRequiredReason:]: 0 = no need for the setup assistant */
static void (*original_set_setup_required_reason)(id self, SEL selector, long reason);

static void
set_setup_required_reason(id self, SEL selector, long reason)
{
	if (reason != 0) {
		say("hakios: SpringBoard wants the setup assistant (reason %ld); not here\n", reason);
	}
	original_set_setup_required_reason(self, selector, 0);
}

/*
 * ManagedConfiguration / LaunchServices first-boot livelock breaker (iPadOS 26.1):
 * Without an MDM server or pre-migrated MCMeta.plist, BYSetupAssistantNeedsToRun blocks
 * SpringBoard's main thread in -[MCProfileConnection checkIn] for ~120 s, and
 * -[FBSApplicationLibrary _load] -> -[_LSApplicationState isRestricted] thrashes
 * ___MCHasMigrated_block_invoke + clearAllValues across all app records for >200 s.
 */
static BOOL
hk_return_no(__unused id self, __unused SEL selector)
{
	return NO;
}

static void
hk_noop(__unused id self, __unused SEL selector)
{
}

static id
hk_return_nil(__unused id self, __unused SEL selector)
{
	return nil;
}

/*
 * PosterBoard crash prevention (iPadOS 26.1 on sapphire):
 *
 * PosterBoard spawns wallpaper extension processes (CollectionsPoster, Unity2025Poster,
 * PridePoster, EmojiPoster, GradientPoster, PhotosPosterProvider, MercuryPoster, UnityPoster)
 * which all try to dlopen PosterUIFoundation — a framework that is not in the dyld shared
 * cache here. Each extension crashes (SIGABRT), PosterBoard crashes, and SpringBoard crashes
 * too because it was waiting on PosterBoard's scene connection.
 *
 * Fix: prevent SpringBoard from creating the PosterBoard scene at all, and prevent
 * FBExtensionRegistrar from spawning poster-related extension processes. The lock screen
 * renders a solid dark background instead of the wallpaper poster.
 */

typedef CGImageRef (*sapphire_heif_decode_fn)(const char *path);

static void
hk_scan_wallpaper_dir(const char *dir, int depth, char best_path[1024], off_t *best_score, unsigned *logged)
{
	DIR *d;
	struct dirent *ent;

	if (depth > 7 || dir == NULL || (d = opendir(dir)) == NULL) {
		return;
	}
	while ((ent = readdir(d)) != NULL) {
		char full[1024];
		struct stat st;

		if (ent->d_name[0] == '.') {
			continue;
		}
		if (strstr(ent->d_name, ".lproj") != NULL) {
			continue;
		}
		if (snprintf(full, sizeof(full), "%s/%s", dir, ent->d_name) >= (int)sizeof(full)) {
			continue;
		}
		if (stat(full, &st) != 0) {
			continue;
		}
		if (S_ISDIR(st.st_mode)) {
			hk_scan_wallpaper_dir(full, depth + 1, best_path, best_score, logged);
			continue;
		}
		if (!S_ISREG(st.st_mode) || st.st_size < 16384) {
			continue;
		}
		size_t nl = strlen(ent->d_name);
		bool is_img = (nl > 5 && (strcasecmp(ent->d_name + nl - 5, ".heic") == 0 ||
		                          strcasecmp(ent->d_name + nl - 5, ".heif") == 0 ||
		                          strcasecmp(ent->d_name + nl - 5, ".jpeg") == 0)) ||
		              (nl > 4 && (strcasecmp(ent->d_name + nl - 4, ".png") == 0 ||
		                          strcasecmp(ent->d_name + nl - 4, ".jpg") == 0));
		if (!is_img) {
			continue;
		}
		if (strstr(full, "Mask") != NULL || strstr(full, "Patch") != NULL ||
		    strstr(full, "Edge") != NULL || strstr(full, "Floating") != NULL ||
		    strstr(full, "Glass.HEIC") != NULL) {
			continue;
		}
		if ((*logged)++ < 16) {
			say("hakios: wallpaper file[%u]: %s (%lld bytes)\n", *logged, full, (long long)st.st_size);
		}
		off_t score = st.st_size;
		if (strstr(full, "Thumbnail") != NULL || strstr(full, "thumbnail") != NULL || strstr(full, "Preview") != NULL) {
			score /= 16;
		}
		if (strstr(full, "Background Light") != NULL) {
			/* Pure opaque 1620x1080 stock iPadOS wallpaper (no alpha cutout aux image) */
			score = score * 8 + 8000000;
		} else if (strstr(full, "Background Dark") != NULL) {
			score = score * 4 + 4000000;
		} else if (strstr(full, "Lake And Mountains") != NULL) {
			score *= 2;
		} else if (strstr(full, "iPad") != NULL || strstr(full, "Default") != NULL) {
			score += 262144;
		}
		if (strstr(full, "Dark") == NULL) {
			score += 65536;
		}
		if (score > *best_score) {
			*best_score = score;
			strlcpy(best_path, full, 1024);
		}
	}
	closedir(d);
}

static id
hk_load_default_wallpaper_image(void)
{
	static dispatch_once_t wp_once;
	static id cached_img = NULL;

	dispatch_once(&wp_once, ^{
		static const char *const direct_stock[] = {
			"/System/Library/PrivateFrameworks/SpringBoardUIServices.framework/Full-Screen-Apps-Light.ca/assets/wallpaper.jpg",
		};
		static const char *const roots[] = {
			"/Library/Wallpaper",
			"/System/Library/Wallpaper",
			"/System/Cryptexes/OS/System/Library/Wallpaper",
			"/System/Library/PrivateFrameworks/WallpaperKit.framework",
		};
		char best[1024] = "";
		off_t best_score = 0;
		unsigned logged = 0;

		for (size_t i = 0; i < sizeof(direct_stock) / sizeof(direct_stock[0]); i++) {
			struct stat st;
			if (stat(direct_stock[i], &st) == 0 && S_ISREG(st.st_mode) && st.st_size >= 16384) {
				strlcpy(best, direct_stock[i], sizeof(best));
				best_score = st.st_size;
				break;
			}
		}
		if (best[0] == '\0') {
			for (size_t i = 0; i < sizeof(roots) / sizeof(roots[0]); i++) {
				hk_scan_wallpaper_dir(roots[i], 0, best, &best_score, &logged);
			}
		}
		if (best[0] == '\0') {
			say("hakios: wallpaper: no stock image files found under Wallpaper dirs (using gradient)\n");
			return;
		}
		say("hakios: wallpaper: selected %s (score=%lld)\n", best, (long long)best_score);
		Class uiimage = objc_getClass("UIImage");
		Class nsstr = objc_getClass("NSString");
		size_t bl = strlen(best);
		bool is_heic = (bl > 5 && (strcasecmp(best + bl - 5, ".heic") == 0 || strcasecmp(best + bl - 5, ".heif") == 0));

		if (is_heic && uiimage != NULL) {
			void *heif_lib = dlopen("/redwood/lib/SapphireHEIF.dylib", RTLD_NOW);
			if (heif_lib == NULL) {
				heif_lib = dlopen("/var/jb/usr/lib/TweakInject/SapphireHEIF.dylib", RTLD_NOW);
			}
			sapphire_heif_decode_fn dec = heif_lib != NULL ?
			    (sapphire_heif_decode_fn)dlsym(heif_lib, "sapphire_heif_decode_file") : NULL;
			if (dec != NULL) {
				CGImageRef cg = dec(best);
				if (cg != NULL) {
					id img = ((id (*)(Class, SEL, CGImageRef))objc_msgSend)(uiimage,
					    sel_registerName("imageWithCGImage:"), cg);
					if (img != NULL) {
						cached_img = ((id (*)(id, SEL))objc_msgSend)(img, sel_registerName("retain"));
					}
					CGImageRelease(cg);
				}
			} else {
				say("hakios: wallpaper: SapphireHEIF decode symbol unavailable (%p)\n", heif_lib);
			}
		}
		if (cached_img == NULL && uiimage != NULL && nsstr != NULL) {
			id path_obj = ((id (*)(Class, SEL, const char *))objc_msgSend)(nsstr,
			    sel_registerName("stringWithUTF8String:"), best);
			id img = path_obj != NULL ? ((id (*)(Class, SEL, id))objc_msgSend)(uiimage,
			    sel_registerName("imageWithContentsOfFile:"), path_obj) : NULL;
			if (img != NULL) {
				cached_img = ((id (*)(id, SEL))objc_msgSend)(img, sel_registerName("retain"));
			}
		}
		say("hakios: wallpaper: decoded UIImage=%p from %s\n", (void *)cached_img, best);
	});
	return cached_img;
}

static CGColorRef
hk_make_srgb(CGFloat r, CGFloat g, CGFloat b, CGFloat a)
{
	CGColorSpaceRef cs = CGColorSpaceCreateDeviceRGB();
	CGFloat comps[4] = { r, g, b, a };
	CGColorRef c = cs != NULL ? CGColorCreate(cs, comps) : NULL;
	if (cs != NULL) {
		CGColorSpaceRelease(cs);
	}
	return c;
}

static void
hk_poster_remote_view_did_load(id self, __unused SEL selector)
{
	struct objc_super sup = {
		.receiver = self,
		.super_class = objc_getClass("UIViewController"),
	};
	if (sup.super_class != NULL) {
		((void (*)(struct objc_super *, SEL))objc_msgSendSuper)(&sup, sel_registerName("viewDidLoad"));
	}
	id view = ((id (*)(id, SEL))objc_msgSend)(self, sel_registerName("view"));
	if (view == NULL) {
		return;
	}
	((void (*)(id, SEL, BOOL))objc_msgSend)(view, sel_registerName("setOpaque:"), YES);
	CGRect bounds = ((CGRect (*)(id, SEL))objc_msgSend)(view, sel_registerName("bounds"));
	if (bounds.size.width < 10.0 || bounds.size.height < 10.0) {
		Class scr_cls = objc_getClass("UIScreen");
		id scr = scr_cls != NULL ? ((id (*)(Class, SEL))objc_msgSend)(scr_cls, sel_registerName("mainScreen")) : NULL;
		if (scr != NULL) {
			bounds = ((CGRect (*)(id, SEL))objc_msgSend)(scr, sel_registerName("bounds"));
		}
		if (bounds.size.width < 10.0 || bounds.size.height < 10.0) {
			bounds = CGRectMake(0.0, 0.0, 540.0, 1200.0);
		}
	}

	id wp_img = hk_load_default_wallpaper_image();
	Class iv_cls = objc_getClass("UIImageView");
	if (wp_img != NULL && iv_cls != NULL) {
		id iv = ((id (*)(Class, SEL))objc_msgSend)(iv_cls, sel_registerName("alloc"));
		iv = ((id (*)(id, SEL, CGRect))objc_msgSend)(iv, sel_registerName("initWithFrame:"), bounds);
		if (iv != NULL) {
			((void (*)(id, SEL, id))objc_msgSend)(iv, sel_registerName("setImage:"), wp_img);
			/* UIViewContentModeScaleAspectFill = 2, FlexibleWidth|FlexibleHeight = 18 */
			((void (*)(id, SEL, long))objc_msgSend)(iv, sel_registerName("setContentMode:"), 2L);
			((void (*)(id, SEL, unsigned long))objc_msgSend)(iv, sel_registerName("setAutoresizingMask:"), 18UL);
			((void (*)(id, SEL, BOOL))objc_msgSend)(iv, sel_registerName("setClipsToBounds:"), YES);
			((void (*)(id, SEL, id))objc_msgSend)(view, sel_registerName("addSubview:"), iv);
			((void (*)(id, SEL))objc_msgSend)(iv, sel_registerName("release"));
			return;
		}
	}

	/* Fallback iPadOS 26 multi-stop ocean/sky gradient when PosterBoard procedural assets have no raster image */
	Class grad_cls = objc_getClass("CAGradientLayer");
	Class arr_cls = objc_getClass("NSMutableArray");
	id layer = ((id (*)(id, SEL))objc_msgSend)(view, sel_registerName("layer"));
	if (grad_cls != NULL && arr_cls != NULL && layer != NULL) {
		id grad = ((id (*)(Class, SEL))objc_msgSend)(grad_cls, sel_registerName("layer"));
		id cols = ((id (*)(Class, SEL))objc_msgSend)(arr_cls, sel_registerName("array"));
		CGColorRef c0 = hk_make_srgb(0.08, 0.16, 0.38, 1.0);
		CGColorRef c1 = hk_make_srgb(0.11, 0.36, 0.64, 1.0);
		CGColorRef c2 = hk_make_srgb(0.16, 0.56, 0.78, 1.0);
		CGColorRef c3 = hk_make_srgb(0.22, 0.30, 0.58, 1.0);
		if (grad != NULL && cols != NULL && c0 && c1 && c2 && c3) {
			((void (*)(id, SEL, id))objc_msgSend)(cols, sel_registerName("addObject:"), (id)c0);
			((void (*)(id, SEL, id))objc_msgSend)(cols, sel_registerName("addObject:"), (id)c1);
			((void (*)(id, SEL, id))objc_msgSend)(cols, sel_registerName("addObject:"), (id)c2);
			((void (*)(id, SEL, id))objc_msgSend)(cols, sel_registerName("addObject:"), (id)c3);
			((void (*)(id, SEL, CGRect))objc_msgSend)(grad, sel_registerName("setFrame:"), bounds);
			((void (*)(id, SEL, id))objc_msgSend)(grad, sel_registerName("setColors:"), cols);
			((void (*)(id, SEL, CGPoint))objc_msgSend)(grad, sel_registerName("setStartPoint:"),
			    CGPointMake(0.15, 0.0));
			((void (*)(id, SEL, CGPoint))objc_msgSend)(grad, sel_registerName("setEndPoint:"),
			    CGPointMake(0.85, 1.0));
			((void (*)(id, SEL, id, unsigned))objc_msgSend)(layer, sel_registerName("insertSublayer:atIndex:"), grad, 0u);
		}
		if (c0) CGColorRelease(c0);
		if (c1) CGColorRelease(c1);
		if (c2) CGColorRelease(c2);
		if (c3) CGColorRelease(c3);
	}
}

static unsigned
hk_block_poster_methods_on_class(const char *cls_name)
{
	Class cls = objc_getClass(cls_name);
	unsigned int count = 0, patched = 0;
	Method *methods;

	if (cls == NULL) {
		return 0;
	}
	methods = class_copyMethodList(cls, &count);
	if (methods == NULL) {
		return 0;
	}
	for (unsigned int i = 0; i < count; i++) {
		SEL s = method_getName(methods[i]);
		const char *sname = s ? sel_getName(s) : NULL;
		const char *types = method_getTypeEncoding(methods[i]);
		if (sname == NULL || types == NULL) {
			continue;
		}
		if (strstr(sname, "startPoster") != NULL || strstr(sname, "connectPoster") != NULL ||
		    strstr(sname, "updatePosterScene") != NULL || strstr(sname, "activatePoster") != NULL) {
			if (types[0] == 'v') {
				method_setImplementation(methods[i], (IMP)hk_noop);
				patched++;
			}
		} else if (strstr(sname, "createPoster") != NULL) {
			if (types[0] == '@') {
				method_setImplementation(methods[i], (IMP)hk_return_nil);
				patched++;
			}
		}
	}
	free(methods);
	return patched;
}

static void
posterboard_kill(void)
{
	IMP cs_poster, cs_wallpaper, pb_remote;
	unsigned dyn = 0;

	/*
	 * Prevent SpringBoard from creating a PosterBoard scene controller.
	 * CSProminentDisplayCompositeSceneController._createPosterSceneController -> nil
	 */
	cs_poster = replace_method("CSProminentDisplayCompositeSceneController",
	    "_createPosterSceneController", 0, (IMP)hk_return_nil);

	/*
	 * Prevent the cover sheet wallpaper from starting a PosterBoard scene session.
	 */
	cs_wallpaper = replace_method("CSCoverSheetWallpaperViewController",
	    "_startPosterBoardSceneSession", 0, (IMP)hk_noop);

	/*
	 * Also try the iPadOS 26 variant class names, including PBUIPosterWallpaperRemoteViewController
	 * (which otherwise leaves an opaque grey uninitialized scene placeholder on Lock Screen).
	 */
	if (cs_poster == NULL) {
		cs_poster = replace_method("CSProminentDisplaySceneController",
		    "_createPosterSceneController", 0, (IMP)hk_return_nil);
	}
	if (cs_poster == NULL) {
		cs_poster = replace_method("SBCoverSheetPresentationManager",
		    "_posterSceneController", 0, (IMP)hk_return_nil);
	}
	if (cs_wallpaper == NULL) {
		cs_wallpaper = replace_method("CSWallpaperViewController",
		    "_startPosterBoardSceneSession", 0, (IMP)hk_noop);
	}
	pb_remote = replace_method("PBUIPosterWallpaperRemoteViewController",
	    "viewDidLoad", 0, (IMP)hk_poster_remote_view_did_load);

	dyn += hk_block_poster_methods_on_class("PBUIPosterWallpaperRemoteViewController");
	dyn += hk_block_poster_methods_on_class("CSCoverSheetViewController");
	dyn += hk_block_poster_methods_on_class("CSCoverSheetWallpaperViewController");

	say("hakios: PosterBoard kill: scene=%s wallpaper=%s pb_remote=%s dyn=%u (lock screen shows solid background)\n",
	    cs_poster ? "blocked" : "NOT found", cs_wallpaper ? "blocked" : "NOT found",
	    pb_remote ? "black" : "NOT found", dyn);
}

static void
hk_mkdir_p(const char *dir)
{
	char tmp[1024];
	size_t len = strlen(dir);

	if (len == 0 || len >= sizeof(tmp)) {
		return;
	}
	memcpy(tmp, dir, len + 1);
	for (char *p = tmp + 1; *p != '\0'; p++) {
		if (*p == '/') {
			*p = '\0';
			(void)mkdir(tmp, 0755);
			*p = '/';
		}
	}
	(void)mkdir(tmp, 0755);
}

static void
hk_seed_mc_meta_file(const char *path, const char *build)
{
	struct stat st;
	const char *slash;
	char xml[512];
	int fd, n;

	if (path == NULL || path[0] != '/' || (stat(path, &st) == 0 && st.st_size > 32)) {
		return;
	}
	slash = strrchr(path, '/');
	if (slash != NULL && slash > path) {
		char parent[1024];
		size_t plen = (size_t)(slash - path);

		if (plen < sizeof(parent)) {
			memcpy(parent, path, plen);
			parent[plen] = '\0';
			hk_mkdir_p(parent);
		}
	}
	n = snprintf(xml, sizeof(xml),
	    "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
	    "<!DOCTYPE plist PUBLIC \"-//Apple//DTD PLIST 1.0//EN\" \"http://www.apple.com/DTDs/PropertyList-1.0.dtd\">\n"
	    "<plist version=\"1.0\">\n"
	    "<dict>\n"
	    "\t<key>LastMigratedBuild</key>\n"
	    "\t<string>%s</string>\n"
	    "\t<key>LastMDMMigratedBuild</key>\n"
	    "\t<string>%s</string>\n"
	    "</dict>\n"
	    "</plist>\n", build, build);
	fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
	if (fd >= 0) {
		(void)write(fd, xml, (size_t)n);
		close(fd);
		say("hakios: seeded MCMeta.plist: %s (build %s)\n", path, build);
	}
}

static bool
hk_file_contains_ascii(const char *path, const char *needle)
{
	char buf[8192];
	size_t nlen = strlen(needle);
	int fd = open(path, O_RDONLY);
	if (fd < 0) {
		return false;
	}
	ssize_t r = read(fd, buf, sizeof(buf));
	close(fd);
	if (r <= 0 || (size_t)r < nlen) {
		return false;
	}
	for (size_t i = 0; i + nlen <= (size_t)r; i++) {
		if (memcmp(buf + i, needle, nlen) == 0) {
			return true;
		}
	}
	return false;
}

static void
seed_mc_migrated_once(void)
{
	char build[32] = "23B85";
	size_t bsz = sizeof(build) - 1;
	/*
	 * Pure POSIX paths only: calling MCSystemMetadataFilePath() during SpringBoard's ctor
	 * blocks on containermanagerd XPC for ~100 s before containermanagerd is up.
	 * Also scan /private/var/containers/Shared/SystemGroup/<UUID> so whichever UUID container
	 * containermanagerd assigned to systemgroup.com.apple.configurationprofiles gets MCMeta.plist.
	 */
	static const char *const paths[] = {
		"/private/var/containers/Shared/SystemGroup/systemgroup.com.apple.configurationprofiles/Library/ConfigurationProfiles/MCMeta.plist",
		"/private/var/containers/Shared/SystemGroup/systemgroup.com.apple.configurationprofiles/Library/ConfigurationProfiles/UserSettings/MCMeta.plist",
		"/private/var/containers/Shared/SystemGroup/systemgroup.com.apple.configurationprofiles/Library/ConfigurationProfiles/PublicInfo/MCMeta.plist",
		"/private/var/mobile/Library/ConfigurationProfiles/MCMeta.plist",
		"/private/var/mobile/Library/ConfigurationProfiles/UserSettings/MCMeta.plist",
		"/private/var/mobile/Library/ConfigurationProfiles/PublicInfo/MCMeta.plist",
	};

	(void)sysctlbyname("kern.osversion", build, &bsz, NULL, 0);
	for (unsigned i = 0; i < sizeof(paths) / sizeof(paths[0]); i++) {
		hk_seed_mc_meta_file(paths[i], build);
	}

	DIR *d = opendir("/private/var/containers/Shared/SystemGroup");
	if (d != NULL) {
		struct dirent *de;
		while ((de = readdir(d)) != NULL) {
			if (de->d_name[0] == '.') {
				continue;
			}
			char meta_plist[512], cp_dir[512], p1[640], p2[640], p3[640];
			struct stat st;
			snprintf(meta_plist, sizeof(meta_plist),
			    "/private/var/containers/Shared/SystemGroup/%s/.com.apple.mobile_container_manager.metadata.plist",
			    de->d_name);
			snprintf(cp_dir, sizeof(cp_dir),
			    "/private/var/containers/Shared/SystemGroup/%s/Library/ConfigurationProfiles",
			    de->d_name);
			if (strcmp(de->d_name, "systemgroup.com.apple.configurationprofiles") != 0 &&
			    stat(cp_dir, &st) != 0 &&
			    !hk_file_contains_ascii(meta_plist, "configurationprofiles")) {
				continue;
			}
			snprintf(p1, sizeof(p1), "%s/MCMeta.plist", cp_dir);
			snprintf(p2, sizeof(p2), "%s/UserSettings/MCMeta.plist", cp_dir);
			snprintf(p3, sizeof(p3), "%s/PublicInfo/MCMeta.plist", cp_dir);
			hk_seed_mc_meta_file(p1, build);
			hk_seed_mc_meta_file(p2, build);
			hk_seed_mc_meta_file(p3, build);
		}
		closedir(d);
	}
}

static void
seed_mc_migrated(void)
{
	static bool scheduled;
	seed_mc_migrated_once();
	if (!scheduled) {
		scheduled = true;
		dispatch_queue_t bg = dispatch_get_global_queue(DISPATCH_QUEUE_PRIORITY_DEFAULT, 0);
		dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 4 * NSEC_PER_SEC), bg, ^{
			seed_mc_migrated_once();
		});
		dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 12 * NSEC_PER_SEC), bg, ^{
			seed_mc_migrated_once();
		});
	}
}

/*
 * +[XBApplicationSnapshotManifestImpl _outputFormatForSnapshot:] chooses the file format of the picture
 * SpringBoard takes of an application that leaves the screen: 0 = PNG, 1 and 2 = ATX (an ASTC texture),
 * 3 = JPEG. A device with a wide colour display that can decode ASTC gets ATX, and Darwin compresses it on
 * the processor: fast with the vector code of Apple's cores, but here it takes one core more than ten
 * seconds per picture (under QEMU; seconds on the phone) -- and all that time the application waits for
 * the answer, until the watchdog for scene updates (10 s, there is no setting to scale it) kills it:
 * no application survived going to the background. JPEG takes a fraction of a second; it has no
 * transparency, so a picture that needs it becomes a PNG (which is what Darwin itself does on a device
 * without ASTC).
 */
#define SNAPSHOT_FORMAT_PNG             0
#define SNAPSHOT_FORMAT_JPEG            3

static long
snapshot_output_format(__unused id self, __unused SEL selector, id snapshot)
{
	SEL opaque = sel_registerName("isImageOpaque");

	if (snapshot != NULL && class_getInstanceMethod(object_getClass(snapshot), opaque) != NULL &&
	    ((BOOL (*)(id, SEL))objc_msgSend)(snapshot, opaque)) {
		return SNAPSHOT_FORMAT_JPEG;
	}
	return SNAPSHOT_FORMAT_PNG;
}

/* ---- battery state from redwood's Qualcomm charger stack ----------------------------------------- */

/*
 * Darwin reads battery level through UIDevice.batteryLevel and UIDevice.batteryState; SpringBoard's
 * status bar reads it the same way via SBBatteryController. Where the battery has no power source
 * of its own in the kernel (battery=1, the loader's way through Qualcomm's UEFI charger protocols),
 * we hook the UIDevice accessors to return what XNU publishes as kern.hakios.battery_soc (0..100)
 * and kern.hakios.battery_charging.
 * When the sysctl is missing (battery=1 not in boot-args, or the driver never started) we hand
 * back the value the real implementation computed; the status bar then shows whatever Darwin last
 * knew, which is better than crashing.
 * With adsp=1 the battery is a power source (the service HakiosBattery, an IOPMPowerSource:
 * drivers/power/hakios.battery.cpp), which powerd reads like an iPhone's own, and from it Darwin knows
 * everything by itself; once that service is there, the hooks hand everything to Darwin's own code.
 */
static float  (*original_battery_level)(id self, SEL sel);
static long   (*original_battery_state)(id self, SEL sel);
static BOOL   (*original_battery_view_shows_percentage)(id self, SEL sel);
static void   (*original_battery_view_set_shows_percentage)(id self, SEL sel, BOOL shows);
static BOOL   (*original_battery_view_should_show_bolt)(id self, SEL sel);
static double (*original_battery_view_charge_percent)(id self, SEL sel);
static void   (*original_battery_view_set_charge_percent)(id self, SEL sel, double p);
static double (*original_ring_charging_level)(id self, SEL sel);

static int
sysctl_int(const char *name)
{
	int value = -1;
	size_t size = sizeof(value);

	sysctlbyname(name, &value, &size, NULL, 0);
	return value;
}

/* Is the battery a power source that Darwin reads by itself (see above)? Once it is, it stays one. */
static bool
battery_power_source(void)
{
	static bool found;
	io_service_t service;

	if (!found && (service = IOServiceGetMatchingService(0, IOServiceMatching("HakiosBattery"))) != 0) {
		IOObjectRelease(service);
		found = true;
	}
	return found;
}

/* ---- the cellular items of the status bar, from the kernel's modem ------------------------------ */

/*
 * SpringBoard's SBStatusBarStateAggregator fills the raw status bar data from CoreTelephony, which
 * has no baseband here. Its item updaters take the data and a getter and setter for the field
 * (Darwin userland 16.5: -[SBStatusBarStateAggregator _updateSignalStrengthItem:withData:SIMInfo:barsGetter:
 * barsSetter:], and the like for the service string): the signal one is replaced so that, when the
 * kernel's modem is registered (sysctl kern.hakios.cellular_registered, _bars: hakios.mpss.c),
 * the bars are set and the item switched on (-[... _setItem:enabled:]). The aggregator's whole
 * method list is said once in the log, for the posting to be found; and the signal item is asked
 * to update itself every few seconds while the kernel's state changes.
 */
static void (*original_update_signal_item)(id self, SEL sel, long item, void *data, id sim, void *getter, void *setter);
static id cellular_aggregator;
static int cellular_last_bars = -2, cellular_said;

/* The getters and setters are blocks (their type is "@?"): called through the block's own invoke pointer, with the block first. */
struct block_layout {
	void *isa;
	int flags, reserved;
	void (*invoke)(void *, ...);
};
#define BLOCK_CALL(block, type, ...) ((type)((struct block_layout *)(block))->invoke)((block), __VA_ARGS__)

static void
update_signal_item(id self, SEL sel, long item, void *data, id sim, void *getter, void *setter)
{
	int up = sysctl_int("kern.hakios.cellular_up"), registered = sysctl_int("kern.hakios.cellular_registered");
	int bars = sysctl_int("kern.hakios.cellular_bars"), dbm = sysctl_int("kern.hakios.cellular_dbm");
	int shown;

	cellular_aggregator = self;
	if (original_update_signal_item) {
		original_update_signal_item(self, sel, item, data, sim, getter, setter);
	}
	if (cellular_said++ < 8) {
		say("hakios: cellular: signal item %ld: data %p, SIM info %p, getter %p, setter %p; the kernel says up %d registered %d bars %d dbm %d\n",
		    item, data, (void *)sim, getter, setter, up, registered, bars, dbm);
	}
	/*
	 * Force the signal item on. Darwin hides it unless its own cellular stack (CommCenter, which is
	 * not here) says there is service, so the bars never appear on their own. The kernel knows
	 * the modem's state, so once it is up the item is shown here with the kernel's bars; when the
	 * kernel has a reading but zero bars (a brief "no signal" sample, or a reading just after
	 * registration) at least one bar is forced so the icon is visibly present rather than empty.
	 * modem_bars_off=1 (as a sysctl) is not honoured; set kern.hakios.cellular_up=0 to hide it.
	 */
	/*
	 * The kernel's NAS state alternates between two reports -- "registered, signal not read" and
	 * "not registered, -86 dBm" -- so at the moments it says registered the dBm reads 0. The last
	 * real reading (within a minute) stands in for it.
	 */
	{
		static int last_dbm;
		static time_t last_dbm_at;
		time_t now = time(NULL);

		if (dbm < 0) {
			last_dbm = dbm;
			last_dbm_at = now;
		} else if (last_dbm < 0 && now - last_dbm_at < 60) {
			dbm = last_dbm;
		}
	}
	shown = bars;
	if (shown <= 0 && dbm < 0) {
		shown = dbm >= -95 ? 4 : dbm >= -105 ? 3 : dbm >= -115 ? 2 : 1;   /* derive from dBm when bars is 0 */
	}
	if (shown <= 0 && (up > 0 || registered > 0)) {
		shown = 1;                      /* up but no reading yet: still show the icon */
	}
	if (shown > 5) {
		shown = 5;
	}
	if ((up > 0 || registered > 0) && shown > 0 && setter != NULL && data != NULL) {
		BLOCK_CALL(setter, void (*)(void *, void *, int), data, shown);
		((void (*)(id, SEL, long, BOOL))objc_msgSend)(self, sel_registerName("_setItem:enabled:"), item, YES);
		if (shown != cellular_last_bars) {
			say("hakios: cellular: %d bars shown (item %ld; kernel bars %d, %d dBm, registered %d)\n", shown, item, bars, dbm, registered);
		}
	}
	cellular_last_bars = shown;
}

static void (*original_update_service_item)(id self, SEL sel, long item, void *data, id sim, id other, void *g1, void *s1, void *g2, void *s2,
    void *g3, void *s3, void *g4, void *s4);

/*
 * The service item ("No SIM", the network's name): once the kernel's modem is registered, the
 * network's name (sysctl kern.hakios.cellular_operator) goes in through the item's string setter
 * and the item is switched on.
 */
static void
update_service_item(id self, SEL sel, long item, void *data, id sim, id other, void *g1, void *s1, void *g2, void *s2, void *g3, void *s3,
    void *g4, void *s4)
{
	static int said;
	static char shown[64];
	char name[64] = "";
	size_t size = sizeof(name) - 1;
	int registered = sysctl_int("kern.hakios.cellular_registered");

	if (original_update_service_item) {
		original_update_service_item(self, sel, item, data, sim, other, g1, s1, g2, s2, g3, s3, g4, s4);
	}
	sysctlbyname("kern.hakios.cellular_operator", name, &size, NULL, 0);
	if (said++ < 4) {
		say("hakios: cellular: service item %ld: data %p, SIM info %p, other %p; string getter %p setter %p, content type getter %p "
		    "setter %p; the kernel's network \"%s\"\n", item, data, (void *)sim, (void *)other, g1, s1, g3, s3, name);
	}
	if (registered > 0 && name[0] != 0 && s1 != NULL && data != NULL) {
		CFStringRef string = CFStringCreateWithCString(NULL, name, kCFStringEncodingUTF8);

		if (string != NULL) {
			BLOCK_CALL(s1, void (*)(void *, void *, CFStringRef), data, string);
			((void (*)(id, SEL, long, BOOL))objc_msgSend)(self, sel_registerName("_setItem:enabled:"), item, YES);
			if (strcmp(shown, name) != 0) {
				snprintf(shown, sizeof(shown), "%s", name);
				say("hakios: cellular: service \"%s\" shown (item %ld)\n", name, item);
			}
			CFRelease(string);
		}
	}
}

/*
 * The bars are drawn by UIKit's signal view, whose "signal mode" says how: inactive (all bars grey),
 * searching, or active (the bars that count dark). Darwin's cellular stack (CommCenter, not here)
 * puts it in active mode once there is service; without it the bars stay grey whatever their
 * number. So for the cellular signal view (not the Wi-Fi one), while the kernel says the modem is
 * registered, the mode is made active. The modes seen are said in the log once each.
 */
static void (*original_set_signal_mode)(id self, SEL sel, long mode);
static long cellular_active_mode = 2;  /* _UIStatusBarSignalView: 0 inactive, 1 searching, 2 active */

static void
set_signal_mode(id self, SEL sel, long mode)
{
	static unsigned said_modes;
	const char *name = object_getClassName(self);
	bool cellular = name != NULL && strstr(name, "Cellular") != NULL;
	long wanted = mode;

	if (cellular && mode < 8 && !(said_modes & (1u << mode))) {
		said_modes |= 1u << mode;
		say("hakios: cellular: %s asked for signal mode %ld\n", name, mode);
	}
	if (cellular && sysctl_int("kern.hakios.cellular_registered") > 0 && mode != cellular_active_mode) {
		wanted = cellular_active_mode;
	}
	original_set_signal_mode(self, sel, wanted);
}

static void
signal_view_hook(void)
{
	static const char *const classes[] = { "_UIStatusBarCellularSignalView", "_UIStatusBarSignalView" };

	for (unsigned c = 0; c < sizeof(classes) / sizeof(classes[0]); c++) {
		Class cls = objc_getClass(classes[c]);
		Method method = cls ? class_getInstanceMethod(cls, sel_registerName("setSignalMode:")) : NULL;

		if (method == NULL) {
			say("hakios: cellular: no -[%s setSignalMode:]\n", classes[c]);
			continue;
		}
		original_set_signal_mode = (void (*)(id, SEL, long))method_getImplementation(method);
		method_setImplementation(method, (IMP)set_signal_mode);
		say("hakios: cellular: -[%s setSignalMode:] replaced (types \"%s\"): active while the kernel says registered\n",
		    classes[c], method_getTypeEncoding(method));
		return;         /* the base class's method serves the subclasses */
	}
}

static void
cellular_aggregator_hook(void)
{
	{
		const char *service_selector = "_updateServiceItem:withData:SIMInfo:otherSIMInfo:serviceStringGetter:serviceStringSetter:"
		    "serviceCrossfadeStringGetter:serviceCrossfadeStringSetter:serviceContentTypeGetter:serviceContentTypeSetter:"
		    "serviceBadgeStringGetter:serviceBadgeStringSetter:";
		Class cls = objc_getClass("SBStatusBarStateAggregator");
		Method method = cls ? class_getInstanceMethod(cls, sel_registerName(service_selector)) : NULL;

		if (method) {
			say("hakios: cellular: -[SBStatusBarStateAggregator %s] at %#lx, types \"%s\": looked at\n", service_selector,
			    (uintptr_t)method_getImplementation(method) - slide, method_getTypeEncoding(method));
			original_update_service_item = (void (*)(id, SEL, long, void *, id, id, void *, void *, void *, void *, void *, void *, void *,
			    void *))method_getImplementation(method);
			method_setImplementation(method, (IMP)update_service_item);
		}
	}
	const char *selector = "_updateSignalStrengthItem:withData:SIMInfo:barsGetter:barsSetter:";
	Class cls = objc_getClass("SBStatusBarStateAggregator");
	Method method = cls ? class_getInstanceMethod(cls, sel_registerName(selector)) : NULL;

	if (method == NULL) {
		say("hakios: cellular: no -[SBStatusBarStateAggregator %s]\n", selector);
		return;
	}
	say("hakios: cellular: -[SBStatusBarStateAggregator %s] at %#lx, types \"%s\": replaced\n", selector,
	    (uintptr_t)method_getImplementation(method) - slide, method_getTypeEncoding(method));
	original_update_signal_item = (void (*)(id, SEL, long, void *, id, void *, void *))method_getImplementation(method);
	method_setImplementation(method, (IMP)update_signal_item);
	{
		/* the whole class, once: which updaters and posters there are */
		unsigned count = 0;
		Method *list = class_copyMethodList(cls, &count);
		char line[1024] = "";
		size_t at = 0;

		for (unsigned i = 0; list && i < count; i++) {
			const char *name = sel_getName(method_getName(list[i]));
			size_t n = strlen(name);

			if (at + n + 2 > sizeof(line)) {
				say("hakios: cellular: aggregator methods: %s\n", line);
				line[0] = 0;
				at = 0;
			}
			memcpy(line + at, name, n);
			at += n;
			line[at++] = ' ';
			line[at] = 0;
		}
		if (at) {
			say("hakios: cellular: aggregator methods: %s\n", line);
		}
		free(list);
	}
	/* every 3 s: when the kernel's registration or bars change, the item is asked to update itself */
	dispatch_source_t timer = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0, dispatch_get_main_queue());

	dispatch_source_set_timer(timer, dispatch_time(DISPATCH_TIME_NOW, 3 * NSEC_PER_SEC), 3 * NSEC_PER_SEC, NSEC_PER_SEC / 2);
	dispatch_source_set_event_handler(timer, ^{
		static int last_registered = -2, last_bars = -2;
		int registered = sysctl_int("kern.hakios.cellular_registered"), bars = sysctl_int("kern.hakios.cellular_bars");

		if ((registered != last_registered || bars != last_bars) && cellular_aggregator != nil) {
			SEL update = sel_registerName("_updateSignalStrengthItem");

			last_registered = registered;
			last_bars = bars;
			if (class_getInstanceMethod(object_getClass(cellular_aggregator), update)) {
				((void (*)(id, SEL))objc_msgSend)(cellular_aggregator, update);
				say("hakios: cellular: the signal item asked to update (registered %d, bars %d)\n", registered, bars);
			}
		}
	});
	dispatch_resume(timer);
}

/* UIDevice.batteryLevel: 0.0..1.0; -1.0 if monitoring not enabled */
static float
battery_level(id self, SEL sel)
{
	int soc = sysctl_int("kern.hakios.battery_soc");

	if (soc < 0 || soc > 100 || battery_power_source()) {
		return original_battery_level ? original_battery_level(self, sel) : -1.0f;
	}
	return (float)soc / 100.0f;
}

/* UIDevice.batteryState: 0=unknown 1=unplugged 2=charging 3=full */
static long
battery_state(id self, SEL sel)
{
	int charging = sysctl_int("kern.hakios.battery_charging");
	int present = sysctl_int("kern.hakios.battery_present");
	int plugged = sysctl_int("kern.hakios.battery_charger_present");
	int soc = sysctl_int("kern.hakios.battery_soc");

	if (charging == -1 || present == -1 || plugged == -1 || soc < 0 || soc > 100 || battery_power_source()) {
		return original_battery_state ? original_battery_state(self, sel) : 0;
	}
	if (!present) return 0;
	if (plugged && soc >= 100) return 3;
	return charging ? 2 : 1;
}

/*
 * UIKitCore's status-bar view has its own presentation policy, separate from UIDevice. With the power
 * source it is Darwin's own again: the switch Battery Percentage in Settings > Battery, which the image
 * turns on (SBShowBatteryPercentage in userland/var/mobile/Library/Preferences/com.apple.springboard.plist).
 */
static BOOL
battery_view_shows_percentage(id self, SEL sel)
{
	int soc = sysctl_int("kern.hakios.battery_soc");

	if (soc >= 0 && soc <= 100 && !battery_power_source()) return YES;
	return original_battery_view_shows_percentage ? original_battery_view_shows_percentage(self, sel) : NO;
}

static void
battery_view_set_shows_percentage(id self, SEL sel, BOOL shows)
{
	int soc = sysctl_int("kern.hakios.battery_soc");

	original_battery_view_set_shows_percentage(self, sel, (soc >= 0 && soc <= 100 && !battery_power_source()) ? YES : shows);
}

static BOOL
battery_view_should_show_bolt(id self, SEL sel)
{
	int charging = sysctl_int("kern.hakios.battery_charging");
	int present = sysctl_int("kern.hakios.battery_present");
	int plugged = sysctl_int("kern.hakios.battery_charger_present");

	if (charging != -1 && present != -1 && plugged != -1 && !battery_power_source()) return charging && present && plugged;
	return original_battery_view_should_show_bolt ? original_battery_view_should_show_bolt(self, sel) : NO;
}

/*
 * The actual number the status bar draws. _UIBatteryView keeps the fill fraction (0.0..1.0) in
 * chargePercent; it is set through setChargePercent: and read back for layout. Darwin feeds it from
 * BatteryCenter / IOPowerSources, which is empty on this phone, so without us it sits near zero
 * (the "1%" the user saw). We override both sides: setChargePercent: so the stored value is ours
 * no matter who writes it, and the getter so any layout path that reads it agrees.
 */
static double
battery_view_charge_percent(id self, SEL sel)
{
	int soc = sysctl_int("kern.hakios.battery_soc");

	if (soc >= 0 && soc <= 100 && !battery_power_source()) return (double)soc / 100.0;
	return original_battery_view_charge_percent ? original_battery_view_charge_percent(self, sel) : 0.0;
}

static void
battery_view_set_charge_percent(id self, SEL sel, double p)
{
	int soc = sysctl_int("kern.hakios.battery_soc");

	original_battery_view_set_charge_percent(self, sel, (soc >= 0 && soc <= 100 && !battery_power_source()) ? (double)soc / 100.0 : p);
}

/* The big charging ring on the lock screen (CoverSheet) reads its fill level the same way. */
static double
ring_charging_level(id self, SEL sel)
{
	int soc = sysctl_int("kern.hakios.battery_soc");

	if (soc >= 0 && soc <= 100 && !battery_power_source()) return (double)soc / 100.0;
	return original_ring_charging_level ? original_ring_charging_level(self, sel) : 0.0;
}

/* Keep SpringBoard's normal battery observers awake while the XNU cache changes. */
static void
battery_post_notifications(void)
{
	Class uidev = objc_getClass("UIDevice");
	Class notification_center = objc_getClass("NSNotificationCenter");
	id device = uidev ? ((id (*)(Class, SEL))objc_msgSend)(uidev, sel_registerName("currentDevice")) : nil;
	id center = notification_center ? ((id (*)(Class, SEL))objc_msgSend)(notification_center,
	    sel_registerName("defaultCenter")) : nil;

	if (center != nil && !battery_power_source()) {
		SEL post = sel_registerName("postNotificationName:object:");
		((void (*)(id, SEL, id, id))objc_msgSend)(center, post,
		    (id)CFSTR("UIDeviceBatteryLevelDidChangeNotification"), device);
		((void (*)(id, SEL, id, id))objc_msgSend)(center, post,
		    (id)CFSTR("UIDeviceBatteryStateDidChangeNotification"), device);
	}
	dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 5 * NSEC_PER_SEC), dispatch_get_main_queue(), ^{
		battery_post_notifications();
	});
}

/* ---- the lock screen's clock without a GPU ------------------------------------------------------- */

#define SAPPHIRE_GL "/redwood/lib/libredwood-gl.dylib"
#define HAKIOS_GL   "/redwood/lib/libhakios.gl.dylib"

static bool
has_gpu_service(void)
{
	static const char * const names[] = { "SapphireGPU", "HakiosGPU" };

	for (unsigned i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
		io_service_t gpu = IOServiceGetMatchingService(0, IOServiceMatching(names[i]));
		if (gpu != 0) {
			IOObjectRelease(gpu);
			return true;
		}
	}
	return false;
}

static bool
has_bootarg_flag(const char *arguments, const char *key)
{
	size_t n = strlen(key);

	for (const char *p = arguments; (p = strstr(p, key)) != NULL; p += n) {
		if (p == arguments || p[-1] == ' ') {
			return p[n] != '0';
		}
	}
	return false;
}

/* Does the window server draw with Metal or OpenGL ES on the GPU? */
static bool
gpu_draws(void)
{
	char arguments[1024] = "";
	size_t size = sizeof(arguments) - 1;
	const bool have_args = sysctlbyname("kern.bootargs", arguments, &size, NULL, 0) == 0;
	const bool have_metal_bundle =
	    access("/System/Library/Extensions/HakiosMetal.bundle/HakiosMetal", R_OK) == 0 ||
	    access("/System/Library/Extensions/SapphireMetal.bundle/SapphireMetal", R_OK) == 0 ||
	    access("/redwood/lib/HakiosMetal.bundle/HakiosMetal", R_OK) == 0;
	const bool have_gl_lib = access(SAPPHIRE_GL, R_OK) == 0 || access(HAKIOS_GL, R_OK) == 0;

	if (!has_gpu_service()) {
		return false;
	}
	/* Metal plugin active (sweetmetal=1 or metal=1, or SapphireMetal/HakiosMetal installed without sweetgl=1) */
	if (have_metal_bundle && have_args) {
		if (has_bootarg_flag(arguments, "sweetmetal=") || has_bootarg_flag(arguments, "metal=")) {
			return true;
		}
		if (!has_bootarg_flag(arguments, "sweetgl=") && strstr(arguments, "gpu=0") == NULL &&
		    access("/System/Library/Extensions/HakiosMetal.bundle/HakiosMetal", R_OK) == 0) {
			return true;
		}
	}
	if (!have_gl_lib) {
		return false;
	}
	if (have_args) {
		if (strstr(arguments, "sweetgl=") != NULL) {
			return has_bootarg_flag(arguments, "sweetgl=");
		}
		if (strstr(arguments, "gl=") != NULL) {
			return has_bootarg_flag(arguments, "gl=");
		}
	}
	return true;
}

/*
 * The clock of the lock screen is a "vibrant" view (BSUIVibrancyEffectView in BaseBoardUI): its
 * digits are not drawn, they are a mask -- a copy of them through a colour matrix that keeps red
 * as alpha -- through which the filter vibrantColorMatrix lets the wallpaper behind come out
 * lighter; and a gradient over the whole screen, red at the top, tones the wallpaper down the
 * same way. On the GPU that is what is seen (eagl.c draws the two filters). CoreAnimation's
 * software renderer shows neither: the digits come out red, and the top of the wallpaper as it
 * was. Why was not found out; that renderer is in QuartzCore, not here.
 * Such views have a switch, the user default BSUIVibrancyEffectViewDisabled: with it they show
 * their content as it is drawn, the clock in plain white. It is set for this run of SpringBoard
 * alone (nothing is written), and only where the software renderer draws.
 */
static void
plain_vibrancy(void)
{
	if (gpu_draws()) {
		return;
	}
	CFPreferencesSetAppValue(CFSTR("BSUIVibrancyEffectViewDisabled"), kCFBooleanTrue, kCFPreferencesCurrentApplication);
	say("hakios: SpringBoard: no GPU draws, vibrant views are plain (the lock screen's clock is white)\n");
}

/*
 * Boot-arg ui_lite=1: the system's own "Reduce Transparency" and "Reduce Motion" (Settings, Accessibility), for this
 * boot and, through var_store, the next. CoreAnimation then draws the dock, folders and widgets' platters in plain
 * colours instead of blurring what is behind them every frame, and opens and closes applications with a fade instead
 * of a zoom of the whole home screen -- the two things the Adreno spends a frame's GPU time on through Metal (2
 * November: 6 to 10 ms a frame in motion, ~30 ms for an application's close). ui_lite=0 turns both off again (what
 * var_store kept from a ui_lite=1 boot); without the boot-arg the settings are left alone.
 */
static void
ui_lite(void)
{
	char arguments[1024] = "";
	size_t size = sizeof(arguments) - 1;
	const char *argument;
	CFBooleanRef on;

	if (sysctlbyname("kern.bootargs", arguments, &size, NULL, 0) != 0 ||
	    (argument = strstr(arguments, "ui_lite=")) == NULL || (argument != arguments && argument[-1] != ' ')) {
		return;
	}
	on = argument[8] == '0' ? kCFBooleanFalse : kCFBooleanTrue;
	CFPreferencesSetValue(CFSTR("EnhancedBackgroundContrastEnabled"), on, CFSTR("com.apple.Accessibility"),
	    kCFPreferencesCurrentUser, kCFPreferencesAnyHost);
	CFPreferencesSetValue(CFSTR("ReduceMotionEnabled"), on, CFSTR("com.apple.Accessibility"),
	    kCFPreferencesCurrentUser, kCFPreferencesAnyHost);
	CFPreferencesSynchronize(CFSTR("com.apple.Accessibility"), kCFPreferencesCurrentUser, kCFPreferencesAnyHost);
	notify_post("com.apple.accessibility.cache.enhance.background.contrast");
	notify_post("com.apple.accessibility.cache.reduce.motion");
	say("hakios: SpringBoard: ui_lite=%c: Reduce Transparency and Reduce Motion %s\n", argument[8], on == kCFBooleanTrue ? "on" : "off");
}

/* ---- the side button's long press ---------------------------------------------------------------- */

/*
 * -[SBLockHardwareButton longPress:] is what the side button's long press recognizer calls: Siri
 * (here, its "turn on Siri" sheet, nobody having turned it on). The recognizer is a timer of
 * SpringBoard's own: started when the main thread sees the press, stopped when it sees the release
 * -- and a release it has not got round to is no release. A press of the side button with the
 * display off wakes the display from inside the handling of that very press, which on an iPhone
 * takes no time. Here it takes as long as the software renderer needs for the first picture of the
 * lock screen: a tenth of a second on the phone, a second under QEMU. That is longer than a long
 * press, so there every wake by the button (and by a tap, which is a press of that button made in
 * inject.c) ended with Siri's sheet over the lock screen, however short the press had been.
 * Where the button's events come from -- inject.c, in backboardd -- it is known whether the button
 * is still held; a long press of a button that is not is dropped here.
 */
#define GESTURE_BEGAN                   1       /* UIGestureRecognizerState */
#define GESTURE_ENDED                   3       /* and cancelled, failed after it */

static void (*original_lock_long_press)(id self, SEL selector, id recognizer);

static bool
lock_button_held(void)
{
	static int token = NOTIFY_TOKEN_INVALID;
	uint64_t state = 0;

	if (token == NOTIFY_TOKEN_INVALID && notify_register_check("com.hakios.button.lock", &token) != NOTIFY_STATUS_OK) {
		token = NOTIFY_TOKEN_INVALID;
		return true;
	}
	/* 1 = released; held, or not known: as SpringBoard has it */
	return notify_get_state(token, &state) != NOTIFY_STATUS_OK || state != 1;
}

static void
lock_long_press(id self, SEL selector, id recognizer)
{
	static bool dropping;
	SEL state_selector = sel_registerName("state");
	long state = recognizer != NULL && class_getInstanceMethod(object_getClass(recognizer), state_selector) != NULL ?
	    ((long (*)(id, SEL))objc_msgSend)(recognizer, state_selector) : 0;

	if (state == GESTURE_BEGAN) {
		dropping = !lock_button_held();
		if (dropping) {
			say("hakios: SpringBoard: a long press of the side button, which was released long ago: dropped\n");
		}
	}
	if (dropping) {
		if (state >= GESTURE_ENDED) {
			dropping = false;
		}
		return;
	}
	original_lock_long_press(self, selector, recognizer);
}

/* ---- remote control ------------------------------------------------------------------------------ */

#define UNLOCK_SOURCE_COVER_SHEET       24      /* what the lock screen itself passes */
#define SEND(type, object, name)        ((type (*)(id, SEL))objc_msgSend)((id)(object), sel_registerName(name))
#define RESPONDS(object, name)          ((object) != NULL && class_respondsToSelector(object_getClass((id)(object)), sel_registerName(name)))
#define SEND1(type, object, name, argument_type, argument) \
	((type (*)(id, SEL, argument_type))objc_msgSend)((id)(object), sel_registerName(name), argument)

static void (*original_app_send_event)(id self, SEL selector, id event);
static _Atomic uint32_t g_touch_diag_logged;
static _Atomic uint64_t g_gr_until_ns;          /* gesture states are logged until this time: a touch just came in */
static _Atomic uint32_t g_gr_logged;
static void (*original_gr_set_state)(id self, SEL selector, long state);
static uint64_t hakios_mono_ns(void);
static void hk_verify_control_center(void);

/*
 * Boot #21: where do touches stop? Boot #20 had real taps after the main queue was alive (kernel "touch 0 down/up", y~300)
 * and no TOUCH line at all. Counted here, and said in every heartbeat:
 *   hid    -[UIApplication _handleHIDEvent:] calls (UIKit's entry for what backboardd delivers), by IOHIDEvent type
 *   digi   ... of them digitizer events (type 11)
 *   send   -[UIApplication sendEvent:] calls, any UIEvent type
 *   touch  ... of them UIEventTypeTouches (0)
 * hid=0 means backboardd delivers nothing to SpringBoard; hid>0 with send=0 means UIKit drops it before sendEvent:
 * (hit-test, display match); send>0 with touch=0 means another UIEvent type; touch>0 puts the TOUCH lines back in play.
 */
static _Atomic uint32_t g_n_hid, g_n_digi, g_n_send, g_n_touch;
static void (*original_handle_hid)(id self, SEL selector, void *hid_event);
static int (*p_IOHIDEventGetType)(void *event);

static void
hk_handle_hid_event(id self, SEL selector, void *hid_event)
{
	uint32_t n = atomic_fetch_add_explicit(&g_n_hid, 1, memory_order_relaxed);
	int type = -1;

	if (hid_event != NULL) {
		if (p_IOHIDEventGetType == NULL) {
			p_IOHIDEventGetType = (int (*)(void *))dlsym(RTLD_DEFAULT, "IOHIDEventGetType");
		}
		if (p_IOHIDEventGetType != NULL) {
			type = p_IOHIDEventGetType(hid_event);
		}
	}
	if (type == 11) {
		atomic_fetch_add_explicit(&g_n_digi, 1, memory_order_relaxed);
	}
	if (n < 40 || (type == 11 && atomic_load_explicit(&g_n_digi, memory_order_relaxed) <= 40)) {
		say("hakios: HID #%u type=%d\n", n + 1, type);
	}
	if (original_handle_hid != NULL) {
		original_handle_hid(self, selector, hid_event);
	}
}

/*
 * Boot #20: what the gesture recognizers do with a touch. A state of Began (1), Ended/Recognized (3), Cancelled (4)
 * or Failed (5) is logged, with the view, for 3 s after each touch that reaches -[UIApplication sendEvent:], 300
 * lines at most. A tap on an icon that arrives (TOUCH lines) but whose recognizer only ever fails is not an input
 * problem; no GR lines after a TOUCH means no recognizer saw it.
 */
static void
hk_gr_set_state(id self, SEL selector, long state)
{
	if ((state == 1 || state == 3 || state == 4 || state == 5) &&
	    hakios_mono_ns() < atomic_load_explicit(&g_gr_until_ns, memory_order_relaxed) &&
	    atomic_fetch_add_explicit(&g_gr_logged, 1, memory_order_relaxed) < 300) {
		id vw = RESPONDS(self, "view") ? SEND(id, self, "view") : NULL;

		say("hakios: GR %s state=%ld view=%s\n", object_getClassName(self), state, vw ? object_getClassName(vw) : "nil");
	}
	if (original_gr_set_state != NULL) {
		original_gr_set_state(self, selector, state);
	}
}

static void layer_line(id layer, const char *role, int depth);
static void hk_windows_summary(const char *tag);

static void
hk_app_send_event(id self, SEL selector, id event)
{
	if (event != NULL) {
		long t = RESPONDS(event, "type") ? SEND(long, event, "type") : -1;
		uint32_t n = atomic_fetch_add_explicit(&g_n_send, 1, memory_order_relaxed);

		if (t == 0) {
			atomic_fetch_add_explicit(&g_n_touch, 1, memory_order_relaxed);
		}
		if (n < 24) {
			say("hakios: SEND #%u uitype=%ld class=%s\n", n + 1, t, object_getClassName(event));
		}
	}
	if (event != NULL && RESPONDS(event, "type") && SEND(long, event, "type") == 0) {
		atomic_store_explicit(&g_gr_until_ns, hakios_mono_ns() + 3ULL * NSEC_PER_SEC, memory_order_relaxed);
	}
	if (event != NULL && atomic_load_explicit(&g_touch_diag_logged, memory_order_relaxed) < 64) {
		long etype = RESPONDS(event, "type") ? SEND(long, event, "type") : -1;
		if (etype == 0 && RESPONDS(event, "allTouches")) {
			id all = SEND(id, event, "allTouches");
			id objs = (all != NULL && RESPONDS(all, "allObjects")) ? SEND(id, all, "allObjects") : NULL;
			unsigned long cnt = (objs != NULL && RESPONDS(objs, "count")) ? SEND(unsigned long, objs, "count") : 0;
			for (unsigned long i = 0; i < cnt; i++) {
				id t = ((id (*)(id, SEL, unsigned long))objc_msgSend)(objs, sel_registerName("objectAtIndex:"), i);
				long phase = (t != NULL && RESPONDS(t, "phase")) ? SEND(long, t, "phase") : -1;
				/* Log Began (0), Ended (3), Cancelled (4) */
				if (phase == 0 || phase == 3 || phase == 4) {
					uint32_t seq = atomic_fetch_add_explicit(&g_touch_diag_logged, 1, memory_order_relaxed);
					if (seq < 64) {
						/* latency of the event: system uptime now minus its timestamp (seconds); clk: the offset
						 * between continuous and absolute time (ticks), the timestamp-clock hypothesis */
						id pi = SEND(id, objc_getClass("NSProcessInfo"), "processInfo");
						double ts = RESPONDS(event, "timestamp") ? SEND(double, event, "timestamp") : -1.0;
						double up = pi != NULL ? SEND(double, pi, "systemUptime") : -1.0;
						long long clk = (long long)(mach_continuous_time() - mach_absolute_time());
						id win = RESPONDS(t, "window") ? SEND(id, t, "window") : NULL;
						id vw = RESPONDS(t, "view") ? SEND(id, t, "view") : NULL;
						unsigned long taps = RESPONDS(t, "tapCount") ? SEND(unsigned long, t, "tapCount") : 0;
						CGPoint pt = RESPONDS(t, "locationInView:") ?
						    ((CGPoint (*)(id, SEL, id))objc_msgSend)(t, sel_registerName("locationInView:"), nil) :
						    (CGPoint){ -1.0, -1.0 };
						double wlvl = (win != NULL && RESPONDS(win, "windowLevel")) ? SEND(double, win, "windowLevel") : -1.0;
						BOOL wuie = (win != NULL && RESPONDS(win, "isUserInteractionEnabled")) ?
						    SEND(BOOL, win, "isUserInteractionEnabled") : NO;
						id grs = RESPONDS(t, "gestureRecognizers") ? SEND(id, t, "gestureRecognizers") : NULL;
						unsigned long ngr = (grs != NULL && RESPONDS(grs, "count")) ? SEND(unsigned long, grs, "count") : 0;
						id gr0 = (ngr > 0) ? ((id (*)(id, SEL, unsigned long))objc_msgSend)(grs, sel_registerName("objectAtIndex:"), 0) : NULL;
						say("hakios: TOUCH #%u phase=%ld taps=%lu n=%lu loc=(%.1f,%.1f) lat=%.3f clk=%lld win=%s(lvl=%.1f,uie=%d) view=%s grs=%lu(%s)\n",
						    seq + 1, phase, taps, cnt, pt.x, pt.y, up - ts, clk,
						    win ? object_getClassName(win) : "nil", wlvl, wuie ? 1 : 0,
						    vw ? object_getClassName(vw) : "nil",
						    ngr, gr0 ? object_getClassName(gr0) : "-");
					}
				}
			}
		}
	}
	if (original_app_send_event != NULL) {
		original_app_send_event(self, selector, event);
	}
	{
		static _Atomic uint32_t g_cc_inspected;
		if (event != NULL && atomic_load_explicit(&g_cc_inspected, memory_order_relaxed) < 2) {
			long etype = RESPONDS(event, "type") ? SEND(long, event, "type") : -1;
			if (etype == 0 && RESPONDS(event, "allTouches")) {
				id all = SEND(id, event, "allTouches");
				id t0 = (all != NULL && RESPONDS(all, "anyObject")) ? SEND(id, all, "anyObject") : NULL;
				long ph = (t0 != NULL && RESPONDS(t0, "phase")) ? SEND(long, t0, "phase") : -1;
				CGPoint p0 = (t0 != NULL && RESPONDS(t0, "locationInView:")) ?
				    ((CGPoint (*)(id, SEL, id))objc_msgSend)(t0, sel_registerName("locationInView:"), nil) :
				    (CGPoint){ 0.0, 999.0 };
				if (ph == 0 && p0.y >= 0.0 && p0.y <= 40.0 && p0.x >= 300.0) {
					if (atomic_fetch_add_explicit(&g_cc_inspected, 1, memory_order_relaxed) < 2) {
						dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(1.2 * NSEC_PER_SEC)),
						    dispatch_get_main_queue(), ^{
							hk_windows_summary("cc-swipe");
							Class wcls = objc_getClass("UIWindow");
							SEL allw = sel_registerName("allWindowsIncludingInternalWindows:onlyVisibleWindows:");
							id wins = wcls && class_getClassMethod(wcls, allw) ?
							    ((id (*)(Class, SEL, BOOL, BOOL))objc_msgSend)(wcls, allw, 1, 1) : NULL;
							for (long wi = 0; wins != NULL && wi < SEND(long, wins, "count"); wi++) {
								id w = SEND1(id, wins, "objectAtIndex:", long, wi);
								const char *wn = object_getClassName(w);
								if (wn != NULL && (strstr(wn, "ControlCenter") != NULL || strstr(wn, "CoverSheet") != NULL)) {
									say("hakios: cc-dump window %s:\n", wn);
									layer_line(SEND(id, w, "layer"), "", 1);
									if (strstr(wn, "ControlCenter") != NULL) {
										hk_verify_control_center();
									}
								}
							}
						});
					}
				}
			}
		}
	}
}

static void
hk_dismiss_coversheet_if_presented(const char *tag)
{
	Class csm_cls = objc_getClass("SBCoverSheetPresentationManager");
	id csm = (csm_cls != NULL && class_getClassMethod(csm_cls, sel_registerName("sharedInstance")) != NULL) ?
	    SEND(id, csm_cls, "sharedInstance") : NULL;
	Class lsm_cls = objc_getClass("SBLockScreenManager");
	id lsm = (lsm_cls != NULL && class_getClassMethod(lsm_cls, sel_registerName("sharedInstance")) != NULL) ?
	    SEND(id, lsm_cls, "sharedInstance") : NULL;
	BOOL locked = (lsm != NULL && RESPONDS(lsm, "isUILocked")) ? SEND(BOOL, lsm, "isUILocked") : NO;
	BOOL presented = (csm != NULL && RESPONDS(csm, "isVisible")) ? SEND(BOOL, csm, "isVisible") :
	    ((csm != NULL && RESPONDS(csm, "isPresented")) ? SEND(BOOL, csm, "isPresented") : NO);

	say("hakios: coversheet(%s): lsm=%p locked=%d csm=%p visible/presented=%d\n",
	    tag, (void *)lsm, locked ? 1 : 0, (void *)csm, presented ? 1 : 0);

	if (csm != NULL && !locked && presented) {
		SEL set_vis = sel_registerName("setCoverSheetPresented:animated:withCompletion:");
		if (class_respondsToSelector(object_getClass(csm), set_vis)) {
			((void (*)(id, SEL, BOOL, BOOL, id))objc_msgSend)(csm, set_vis, NO, NO, nil);
			say("hakios: coversheet(%s): forced setCoverSheetPresented:NO\n", tag);
		}
	}
}

static void
unlock(void)
{
	Class cls = objc_getClass("SBLockScreenManager");
	SEL shared = sel_registerName("sharedInstance"), locked = sel_registerName("isUILocked");
	SEL unlock_ui = sel_registerName("unlockUIFromSource:withOptions:");
	id manager;
	struct stat ist;

	say("hakios: IconState.plist exists=%d DesiredIconState=%d\n",
	    stat("/private/var/mobile/Library/SpringBoard/IconState.plist", &ist) == 0 ? (int)ist.st_size : -1,
	    stat("/private/var/mobile/Library/SpringBoard/DesiredIconState.plist", &ist) == 0 ? (int)ist.st_size : -1);

	if (cls == NULL || class_getClassMethod(cls, shared) == NULL || class_getInstanceMethod(cls, locked) == NULL ||
	    class_getInstanceMethod(cls, unlock_ui) == NULL) {
		say("hakios: unlock: SBLockScreenManager is not what it was\n");
		return;
	}
	manager = ((id (*)(Class, SEL))objc_msgSend)(cls, shared);
	if (manager == NULL) {
		say("hakios: unlock: no lock screen manager yet\n");
	} else if (!((BOOL (*)(id, SEL))objc_msgSend)(manager, locked)) {
		say("hakios: unlock: not locked\n");
	} else {
		BOOL done = ((BOOL (*)(id, SEL, long, id))objc_msgSend)(manager, unlock_ui, UNLOCK_SOURCE_COVER_SHEET, NULL);
		if (!done) {
			/* Fallback source 17 (programmatic / system) on iPadOS 26 if CoverSheet source 24 is rejected */
			done = ((BOOL (*)(id, SEL, long, id))objc_msgSend)(manager, unlock_ui, 17, NULL);
		}
		say("hakios: unlock: asked, answer %d (locked now=%d)\n", done,
		    ((BOOL (*)(id, SEL))objc_msgSend)(manager, locked) ? 1 : 0);
	}
	hk_dismiss_coversheet_if_presented("unlock");
}

/*
 * The poster switcher: on Darwin userland 16 a long press on the lock screen's wallpaper shrinks it into a
 * row of posters to choose from or customize. The row is PosterBoard's, an application scene of
 * that process which the lock screen hosts (CSPosterSwitcherViewController, a CALayerHost of the
 * context of PosterBoard's window over an opaque black layer). PosterBoard does lay it out -- its
 * window has the posters, "Customize" and "+", the hosted context is that window's, the scene is
 * in the foreground -- but the window server draws nothing of that context, with either
 * renderer, so what is left is the black layer under it, until a swipe up takes the switcher
 * away. Why is not known: the display is not in secure mode, SpringBoard counts the user as
 * authenticated, the same nesting of hosted contexts works for the wallpaper itself.
 * Until it is, the switcher is not offered, the way SpringBoard itself withholds it where it has
 * none (an iPad, Guided Access): its policy says the capability is not there, and the long press
 * does nothing.
 */
static BOOL
poster_switcher_allowed(__unused id self, __unused SEL selector, id *explanation)
{
	if (explanation != NULL) {
		*explanation = (id)CFSTR("the poster switcher is not shown here (see inject_sb.c)");
	}
	return NO;
}

/*
 * What SpringBoard has put on the screen, as CoreAnimation has it: every layer of every window, a
 * line each -- class and name, place, opacity, what it shows (an image, a colour, another
 * process's layers), and what is done to it: its filters by type with their inputs, in order,
 * the compositing filter, the mask. That is where a picture that comes out wrong on one renderer
 * and right on another is described: the same description goes to both.
 */
static const char *layers_of = "";               /* in another program than SpringBoard: " of" and its name */

static const char *
text_of(id object)
{
	id text = object ? SEND(id, object, "description") : NULL;

	return text ? SEND(const char *, text, "UTF8String") : "-";
}

/*
 * SpringBoard sig 6 at t~170 s (boot #10): objc_exception_throw out of ___forwarding___, i.e. an
 * "unrecognized selector" sent to an object whose class lives in the poster UI stack (heap strings:
 * PBUIPosterWallpaperRemoteViewController, PosterUIFoundation "no such file"). The poster framework
 * is not in the cache here, so some poster-side object answers nothing.
 *
 * 1. Log every uncaught NSException (name, reason, symbols, unslid return addresses) to the console.
 * 2. Log every "unrecognized selector" (class + selector) just before it is raised.
 * 3. For classes whose name starts with a poster prefix, answer an unknown selector with a no-op
 *    returning 0/nil/NO (methodSignatureForSelector: + forwardInvocation: on NSObject) instead of throwing.
 */
extern void NSSetUncaughtExceptionHandler(void (*handler)(id exception));

static id (*orig_method_signature)(id, SEL, SEL);
static void (*orig_forward_invocation)(id, SEL, id);
static void (*orig_does_not_recognize)(id, SEL, SEL);
static _Atomic uint32_t g_poster_swallowed;

static bool
poster_class_name(const char *name)
{
	static const char *const prefixes[] = { "PBUI", "PRUI", "PRS", "PosterBoard", "PUIPoster" };
	size_t i;

	if (name == NULL) {
		return false;
	}
	for (i = 0; i < sizeof(prefixes) / sizeof(prefixes[0]); i++) {
		if (strncmp(name, prefixes[i], strlen(prefixes[i])) == 0) {
			return true;
		}
	}
	return false;
}

static void
exception_log(id exception)
{
	id stack = exception ? SEND(id, exception, "callStackSymbols") : NULL;
	id addrs = exception ? SEND(id, exception, "callStackReturnAddresses") : NULL;
	unsigned long n = stack ? SEND(unsigned long, stack, "count") : 0;
	unsigned long m = addrs ? SEND(unsigned long, addrs, "count") : 0;
	unsigned long i;

	say("hakios: EXCEPTION %s: %s\n", text_of(exception ? SEND(id, exception, "name") : NULL),
	    text_of(exception ? SEND(id, exception, "reason") : NULL));
	for (i = 0; i < m && i < 48; i++) {
		id num = ((id (*)(id, SEL, unsigned long))objc_msgSend)(addrs, sel_registerName("objectAtIndex:"), i);
		unsigned long long a = num ? SEND(unsigned long long, num, "unsignedLongLongValue") : 0;

		say("hakios: EXC addr[%lu] %#llx (unslid %#llx)\n", i, a, a - (unsigned long long)slide);
	}
	for (i = 0; i < n && i < 48; i++) {
		id line = ((id (*)(id, SEL, unsigned long))objc_msgSend)(stack, sel_registerName("objectAtIndex:"), i);

		say("hakios: EXC sym[%lu] %s\n", i, text_of(line));
	}
}

static id
hk_method_signature(id self, SEL selector, SEL asked)
{
	id sig = orig_method_signature(self, selector, asked);

	if (sig == NULL && self != NULL) {
		const char *name = class_getName(object_getClass(self));

		if (poster_class_name(name)) {
			if (atomic_fetch_add(&g_poster_swallowed, 1) < 64) {
				say("hakios: poster guard: -[%s %s] unknown; answering 0\n", name, sel_getName(asked));
			}
			sig = ((id (*)(Class, SEL, const char *))objc_msgSend)(objc_getClass("NSMethodSignature"),
			    sel_registerName("signatureWithObjCTypes:"), "q@:");
		}
	}
	return sig;
}

static void
hk_forward_invocation(id self, SEL selector, id invocation)
{
	if (self != NULL && invocation != NULL && poster_class_name(class_getName(object_getClass(self)))) {
		long long zero[4] = { 0, 0, 0, 0 };

		((void (*)(id, SEL, void *))objc_msgSend)(invocation, sel_registerName("setReturnValue:"), zero);
		return;
	}
	orig_forward_invocation(self, selector, invocation);
}

static void
hk_does_not_recognize(id self, SEL selector, SEL asked)
{
	say("hakios: UNRECOGNIZED -[%s %s]\n", self ? class_getName(object_getClass(self)) : "nil", sel_getName(asked));
	orig_does_not_recognize(self, selector, asked);
}

static void
poster_guard_install(void)
{
	/*
	 * Do NOT call objc_copyClassList() inside a dyld constructor on OS 26: enumerating 100k+ shared-cache
	 * classes under dyld/libobjc locks stalls SpringBoard's main thread indefinitely before UIApplicationMain.
	 */
	NSSetUncaughtExceptionHandler(exception_log);
	orig_method_signature = (id (*)(id, SEL, SEL))replace_method("NSObject", "methodSignatureForSelector:", 0,
	    (IMP)hk_method_signature);
	orig_forward_invocation = (void (*)(id, SEL, id))replace_method("NSObject", "forwardInvocation:", 0,
	    (IMP)hk_forward_invocation);
	orig_does_not_recognize = (void (*)(id, SEL, SEL))replace_method("NSObject", "doesNotRecognizeSelector:", 0,
	    (IMP)hk_does_not_recognize);
	say("hakios: poster guard: sig=%s fwd=%s dnrs=%s, uncaught-exception logger on\n",
	    orig_method_signature ? "ok" : "no", orig_forward_invocation ? "ok" : "no",
	    orig_does_not_recognize ? "ok" : "no");
}

/*
 * Boot-arg wallpaper_cache=1: the window that shows the wallpaper rasterized by the window server (CALayer's
 * shouldRasterize), drawn from one texture instead of composed again every frame. iOS 16's Collections poster is
 * eight to twelve full-screen layers blended together (textures of 1271 x 1823, 1326 x 1326, 1326 x 1160, ...), 1.5 to
 * 2.4 ms each on the Adreno through Metal: 15 to 20 ms of every frame in which something moves over it (2 November,
 * metal_fps=mainpass), for a picture that does not change -- nothing here moves it (no parallax without a gyroscope).
 * Looked for every 15 s from 20 s on, for windows whose class names a wallpaper or a poster.
 */
static void
wallpaper_cache_pass(void)
{
	static unsigned listed;
	id app = SEND(id, objc_getClass("UIApplication"), "sharedApplication");
	id windows = app != NULL ? SEND(id, app, "windows") : NULL;
	unsigned long count = windows != NULL ? SEND(unsigned long, windows, "count") : 0;
	id screen = SEND(id, objc_getClass("UIScreen"), "mainScreen");
	double scale = screen != NULL ? ((double (*)(id, SEL))objc_msgSend)(screen, sel_registerName("scale")) : 3.0;

	for (unsigned long i = 0; i < count; i++) {
		id window = ((id (*)(id, SEL, unsigned long))objc_msgSend)(windows, sel_registerName("objectAtIndex:"), i);
		const char *name = object_getClassName(window);
		id layer = SEND(id, window, "layer");

		if (listed < 12) {
			id sub = SEND(id, layer, "sublayers");
			say("hakios: SpringBoard: window %lu of %lu: %s, layer %s with %lu sublayers%s\n", i, count, name,
			    layer != NULL ? object_getClassName(layer) : "-", sub != NULL ? SEND(unsigned long, sub, "count") : 0UL,
			    layer != NULL && SEND(BOOL, layer, "shouldRasterize") ? ", rasterized" : "");
		}
		if ((strcasestr(name, "wallpaper") != NULL || strcasestr(name, "poster") != NULL) && layer != NULL &&
		    !SEND(BOOL, layer, "shouldRasterize")) {
			((void (*)(id, SEL, BOOL))objc_msgSend)(layer, sel_registerName("setShouldRasterize:"), YES);
			((void (*)(id, SEL, double))objc_msgSend)(layer, sel_registerName("setRasterizationScale:"), scale);
			say("hakios: SpringBoard: %s rasterized at %g (wallpaper_cache=1)\n", name, scale);
		}
	}
	listed++;
	dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 15 * NSEC_PER_SEC), dispatch_get_main_queue(), ^{
		wallpaper_cache_pass();
	});
}

/*
 * Boot-arg wallpaper_freeze=1: the wallpaper as one still picture. Rasterizing its window (wallpaper_cache=1) did not
 * keep it from being composed again: the poster is another process's layers (PosterBoard's, through a layer host), and
 * its gradients (a 256 x 1 half-float ramp and a 32 x 32 dither each) were still drawn 3509 times in a run at 0.6 ms
 * each, the rasterized copy 1460 times at 1.2 to 3.2 ms (3 November, metal_fps=draws). The home button's animation came
 * at 28 frames a second with it and 78 with the wallpaper hidden (wallpaper_freeze=2).
 *
 * -drawViewHierarchyInRect: answers one colour for it here, secure window or not. So the picture is what is really on
 * the panel: at the home screen, with the window of the icons hidden for a moment (they blink once per boot), the pixels of the IOSurface the window server last showed (kern.hakios.fb_surface) become one opaque view in
 * the wallpaper's window, and what was there is hidden. What that gives up: the wallpaper does not change until the
 * next boot, and the lock screen shows the same picture.
 */
typedef struct { double x, y, width, height; } hk_rect;

static bool wallpaper_hide_only;        /* wallpaper_freeze=2: no picture, the wallpaper hidden (what it costs, measured) */
static const void *wallpaper_frozen_key = &wallpaper_frozen_key;

static id
wallpaper_window(void)
{
	id app = SEND(id, objc_getClass("UIApplication"), "sharedApplication");
	id windows = app != NULL ? SEND(id, app, "windows") : NULL;
	unsigned long count = windows != NULL ? SEND(unsigned long, windows, "count") : 0;

	for (unsigned long i = 0; i < count; i++) {
		id window = ((id (*)(id, SEL, unsigned long))objc_msgSend)(windows, sel_registerName("objectAtIndex:"), i);
		const char *name = object_getClassName(window);

		if (strcasestr(name, "wallpaper") != NULL || strcasestr(name, "poster") != NULL) {
			return window;
		}
	}
	return NULL;
}

/*
 * The picture is kept in /private/var (var_store keeps that across boots), for a screen of another class (fbscale=2
 * fbsubtype=1792: 1.85 times fewer pixels for the GPU), on which the poster draws nothing at all: black.
 */
#define WALLPAPER_KEPT "/var/mobile/Library/hakios-wallpaper.raw"
struct wallpaper_kept { uint32_t magic, width, height, row; };
#define WALLPAPER_MAGIC 0x57504b31

static void
wallpaper_keep(const uint8_t *pixels, size_t width, size_t height, size_t row)
{
	struct wallpaper_kept head = { WALLPAPER_MAGIC, (uint32_t)width, (uint32_t)height, (uint32_t)row };
	int fd = open(WALLPAPER_KEPT ".new", O_WRONLY | O_CREAT | O_TRUNC, 0644);

	if (fd < 0) {
		say("hakios: SpringBoard: wallpaper_freeze: %s cannot be written\n", WALLPAPER_KEPT);
		return;
	}
	bool whole = write(fd, &head, sizeof(head)) == (ssize_t)sizeof(head) &&
	    write(fd, pixels, row * height) == (ssize_t)(row * height);
	close(fd);
	if (whole) {
		rename(WALLPAPER_KEPT ".new", WALLPAPER_KEPT);
		say("hakios: SpringBoard: wallpaper_freeze: the picture kept, %zux%zu\n", width, height);
	}
}

/* The picture kept, redrawn at this screen's pixels (a texture of the screen's own size to sample); NULL: none. */
static id
wallpaper_kept_picture(double width_points, double height_points, double scale)
{
	struct wallpaper_kept head;
	int fd = open(WALLPAPER_KEPT, O_RDONLY);
	id image = NULL;

	if (fd < 0) {
		return NULL;
	}
	if (read(fd, &head, sizeof(head)) == (ssize_t)sizeof(head) && head.magic == WALLPAPER_MAGIC && head.width != 0 && head.height != 0 &&
	    head.row >= head.width * 4 && head.height < 16384) {
		size_t bytes = (size_t)head.row * head.height;
		uint8_t *pixels = malloc(bytes);

		if (pixels != NULL && read(fd, pixels, bytes) == (ssize_t)bytes) {
			size_t w = (size_t)(width_points * scale + 0.5), h = (size_t)(height_points * scale + 0.5);
			CGColorSpaceRef space = CGColorSpaceCreateDeviceRGB();
			CGBitmapInfo info = kCGBitmapByteOrder32Little | kCGImageAlphaNoneSkipFirst;
			CFDataRef data = CFDataCreateWithBytesNoCopy(NULL, pixels, bytes, kCFAllocatorNull);
			CGDataProviderRef provider = CGDataProviderCreateWithCFData(data);
			CGImageRef kept = CGImageCreate(head.width, head.height, 8, 32, head.row, space, info, provider, NULL, false, kCGRenderingIntentDefault);
			CGContextRef context = CGBitmapContextCreate(NULL, w, h, 8, 0, space, info);

			if (kept != NULL && context != NULL) {
				CGContextSetInterpolationQuality(context, kCGInterpolationHigh);
				CGContextDrawImage(context, CGRectMake(0, 0, (CGFloat)w, (CGFloat)h), kept);
				CGImageRef made = CGBitmapContextCreateImage(context);

				if (made != NULL) {
					image = ((id (*)(id, SEL, CGImageRef, double, long))objc_msgSend)((id)objc_getClass("UIImage"),
					    sel_registerName("imageWithCGImage:scale:orientation:"), made, scale, 0L);
					CGImageRelease(made);
				}
			}
			say("hakios: SpringBoard: wallpaper_freeze: the picture kept (%ux%u) drawn at %zux%zu: %s\n", head.width, head.height, w, h,
			    image != NULL ? "yes" : "NO");
			if (context != NULL) CGContextRelease(context);
			if (kept != NULL) CGImageRelease(kept);
			CGDataProviderRelease(provider);
			CFRelease(data);
			CGColorSpaceRelease(space);
		}
		free(pixels);
	}
	close(fd);
	return image;
}

/* A picture of the surface on the panel, opaque, in points of the screen's scale; NULL: none, or all one colour. */
static id
wallpaper_picture(double scale)
{
	uint32_t sid = 0;
	size_t size = sizeof(sid);
	IOSurfaceRef surface;
	id image = NULL;

	if (sysctlbyname("kern.hakios.fb_surface", &sid, &size, NULL, 0) != 0 || sid == 0 ||
	    (surface = IOSurfaceLookup(sid)) == NULL) {
		say("hakios: SpringBoard: wallpaper_freeze=1: no surface on the panel to read (%u)\n", sid);
		return NULL;
	}
	size_t width = IOSurfaceGetWidth(surface), height = IOSurfaceGetHeight(surface), row = IOSurfaceGetBytesPerRow(surface);
	size_t alloc_size = IOSurfaceGetAllocSize(surface);

	if (width == 0 || height == 0 || width > SIZE_MAX / 4 || row < width * 4 ||
	    height > SIZE_MAX / row || (alloc_size != 0 && row * height > alloc_size)) {
		say("hakios: SpringBoard: wallpaper_freeze=1: surface %u has invalid geometry (%zux%zu, row %zu, alloc %zu)\n",
		    sid, width, height, row, alloc_size);
		CFRelease(surface);
		return NULL;
	}
	IOSurfaceLock(surface, kIOSurfaceLockReadOnly, NULL);
	const void *base = IOSurfaceGetBaseAddress(surface);
	CFDataRef pixels = base != NULL ? CFDataCreate(NULL, base, (CFIndex)(row * height)) : NULL;
	IOSurfaceUnlock(surface, kIOSurfaceLockReadOnly, NULL);
	unsigned distinct = 0;
	if (pixels != NULL) {
		const uint8_t *at = CFDataGetBytePtr(pixels);
		uint32_t first = *(const uint32_t *)at;

		for (unsigned k = 0; k < 97; k++) {
			distinct += *(const uint32_t *)(at + (height * k / 97) * row + (width * k / 97) * 4) != first;
		}
	}
	say("hakios: SpringBoard: wallpaper_freeze=1: surface %u, %zux%zu, %zu bytes a row, format %#x: %u of 97 samples unlike the first (%#x)\n",
	    sid, width, height, row, IOSurfaceGetPixelFormat(surface), distinct, pixels != NULL ? *(const uint32_t *)CFDataGetBytePtr(pixels) : 0);
	if (pixels != NULL && distinct >= 10) {
		wallpaper_keep(CFDataGetBytePtr(pixels), width, height, row);
		CGDataProviderRef provider = CGDataProviderCreateWithCFData(pixels);
		CGColorSpaceRef space = CGColorSpaceCreateDeviceRGB();
		CGImageRef cg = CGImageCreate(width, height, 8, 32, row, space, kCGBitmapByteOrder32Little | kCGImageAlphaNoneSkipFirst,
		    provider, NULL, false, kCGRenderingIntentDefault);

		if (cg != NULL) {
			image = ((id (*)(id, SEL, CGImageRef, double, long))objc_msgSend)((id)objc_getClass("UIImage"),
			    sel_registerName("imageWithCGImage:scale:orientation:"), cg, scale, 0L);
			CGImageRelease(cg);
		}
		CGColorSpaceRelease(space);
		CGDataProviderRelease(provider);
	}
	if (pixels != NULL) {
		CFRelease(pixels);
	}
	CFRelease(surface);
	return image;
}

/* The picture into the wallpaper's window, in place of what was shown there (none: only hidden). */
static void
wallpaper_put(id window, id image)
{
	id layer = SEND(id, window, "layer");
	id sublayers = SEND(id, SEND(id, layer, "sublayers"), "copy");
	unsigned long count = sublayers != NULL ? SEND(unsigned long, sublayers, "count") : 0;
	hk_rect bounds = ((hk_rect (*)(id, SEL))objc_msgSend)(window, sel_registerName("bounds"));

	if (image != NULL) {
		id view = ((id (*)(id, SEL, id))objc_msgSend)(SEND(id, objc_getClass("UIImageView"), "alloc"),
		    sel_registerName("initWithImage:"), image);

		((void (*)(id, SEL, hk_rect))objc_msgSend)(view, sel_registerName("setFrame:"), bounds);
		((void (*)(id, SEL, BOOL))objc_msgSend)(view, sel_registerName("setOpaque:"), YES);
		((void (*)(id, SEL, id))objc_msgSend)(window, sel_registerName("addSubview:"), view);
		objc_setAssociatedObject(window, wallpaper_frozen_key, view, OBJC_ASSOCIATION_RETAIN);
		SEND(void, view, "release");
	} else {
		objc_setAssociatedObject(window, wallpaper_frozen_key, window, OBJC_ASSOCIATION_ASSIGN);
	}
	for (unsigned long k = 0; k < count; k++) {
		id sub = ((id (*)(id, SEL, unsigned long))objc_msgSend)(sublayers, sel_registerName("objectAtIndex:"), k);

		((void (*)(id, SEL, BOOL))objc_msgSend)(sub, sel_registerName("setHidden:"), YES);
	}
	if (sublayers != NULL) {
		SEND(void, sublayers, "release");
	}
	say("hakios: SpringBoard: wallpaper_freeze: %s %s (%lu layers hidden)\n", object_getClassName(window),
	    image != NULL ? "is one picture now" : "hidden", count);
}

/* Whether the home screen is what is showing: unlocked, no application in front. */
static bool
wallpaper_home_showing(void)
{
	Class manager = objc_getClass("SBLockScreenManager");
	id shared = manager != NULL ? SEND(id, manager, "sharedInstance") : NULL;
	id app = SEND(id, objc_getClass("UIApplication"), "sharedApplication");

	if (shared == NULL || SEND(BOOL, shared, "isUILocked")) {
		return false;
	}
	/* (a selector nobody answers would abort SpringBoard: unlocked is then all that is known) */
	if (app == NULL || !class_respondsToSelector(object_getClass(app), sel_registerName("_accessibilityFrontMostApplication"))) {
		return app != NULL;
	}
	return SEND(id, app, "_accessibilityFrontMostApplication") == NULL;
}

static void
wallpaper_freeze_pass(unsigned attempt)
{
	id window = wallpaper_window();
	id screen = SEND(id, objc_getClass("UIScreen"), "mainScreen");
	double scale = screen != NULL ? ((double (*)(id, SEL))objc_msgSend)(screen, sel_registerName("scale")) : 3.0;

	if (window != NULL && objc_getAssociatedObject(window, wallpaper_frozen_key) != NULL) {
		return;
	}
	if (window != NULL && !wallpaper_hide_only) {
		hk_rect bounds = ((hk_rect (*)(id, SEL))objc_msgSend)(window, sel_registerName("bounds"));

		if (bounds.width != 375 || bounds.height != 812 || scale != 3.0) {
			id image = wallpaper_kept_picture(bounds.width, bounds.height, scale);

			if (image != NULL) {
				wallpaper_put(window, image);
				return;
			}
			say("hakios: SpringBoard: wallpaper_freeze: no picture kept for this screen (%gx%g at %g): a boot at the iPhone X's screen first\n",
			    bounds.width, bounds.height, scale);
			return;
		}
	}
	if (window == NULL || !wallpaper_home_showing()) {
		if (attempt < 720) {
			dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 5 * NSEC_PER_SEC), dispatch_get_main_queue(), ^{
				wallpaper_freeze_pass(attempt + 1);
			});
		}
		return;
	}
	if (wallpaper_hide_only) {
		wallpaper_put(window, NULL);
		return;
	}
	/* a screen of another class than the iPhone X's: no poster to read off the panel, the picture kept instead */
	{
		hk_rect bounds = ((hk_rect (*)(id, SEL))objc_msgSend)(window, sel_registerName("bounds"));

		if (bounds.width != 375 || bounds.height != 812 || scale != 3.0) {
			id image = wallpaper_kept_picture(bounds.width, bounds.height, scale);

			if (image != NULL) {
				wallpaper_put(window, image);
			} else {
				say("hakios: SpringBoard: wallpaper_freeze: no picture kept for this screen: a boot at the iPhone X's first\n");
			}
			return;
		}
	}
	/* the icons out of the way until the window server has drawn the wallpaper without them */
	id app = SEND(id, objc_getClass("UIApplication"), "sharedApplication");
	id windows = SEND(id, app, "windows");
	unsigned long count = SEND(unsigned long, windows, "count");
	CFMutableArrayRef hidden = CFArrayCreateMutable(NULL, 0, &kCFTypeArrayCallBacks);

	for (unsigned long i = 0; i < count; i++) {
		id other = ((id (*)(id, SEL, unsigned long))objc_msgSend)(windows, sel_registerName("objectAtIndex:"), i);

		/*
		 * Only the window of the icons and the dock: with SpringBoard's other windows hidden as well the screen was all
		 * black (0xff000000 in all 97 samples, 4 November), the wallpaper gone with them.
		 */
		if (strcmp(object_getClassName(other), "SBHomeScreenWindow") == 0 && !SEND(BOOL, other, "isHidden")) {
			((void (*)(id, SEL, BOOL))objc_msgSend)(other, sel_registerName("setHidden:"), YES);
			CFArrayAppendValue(hidden, other);
		}
	}
	dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 300 * NSEC_PER_MSEC), dispatch_get_main_queue(), ^{
		id image = wallpaper_picture(scale);

		for (CFIndex i = 0; i < CFArrayGetCount(hidden); i++) {
			((void (*)(id, SEL, BOOL))objc_msgSend)((id)CFArrayGetValueAtIndex(hidden, i), sel_registerName("setHidden:"), NO);
		}
		CFRelease(hidden);
		if (image != NULL) {
			wallpaper_put(window, image);
		} else if (attempt < 720) {
			dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 20 * NSEC_PER_SEC), dispatch_get_main_queue(), ^{
				wallpaper_freeze_pass(attempt + 1);
			});
		}
	});
}

static void
wallpaper_freeze_say(unsigned times)
{
	dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 60 * NSEC_PER_SEC), dispatch_get_main_queue(), ^{
		id window = wallpaper_window();

		say("hakios: SpringBoard: wallpaper_freeze: the wallpaper's window %s is %s\n", window != NULL ? object_getClassName(window) : "(none)",
		    window != NULL && objc_getAssociatedObject(window, wallpaper_frozen_key) != NULL ? "one picture" : "not frozen");
		if (times > 1) {
			wallpaper_freeze_say(times - 1);
		}
	});
}

static void
wallpaper_freeze(void)
{
	char arguments[1024] = "";
	size_t size = sizeof(arguments) - 1;
	const char *argument;

	if (sysctlbyname("kern.bootargs", arguments, &size, NULL, 0) != 0 ||
	    (argument = strstr(arguments, "wallpaper_freeze=")) == NULL || (argument != arguments && argument[-1] != ' ') ||
	    (argument[17] != '1' && argument[17] != '2')) {
		return;
	}
	wallpaper_hide_only = argument[17] == '2';
	dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 20 * NSEC_PER_SEC), dispatch_get_main_queue(), ^{
		wallpaper_freeze_pass(0);
	});
	/* (said again and again: the log of a long run keeps its beginning and its end) */
	wallpaper_freeze_say(15);
}

/*
 * The iPhone X's 375 x 812 points at 2 pixels a point (fbscale=2: the layout as it is at 3, with fewer pixels to draw):
 * UIKit has no status bar for that and shows its fallback, a red bar reading rdar://45025538; nor for this panel's own
 * 360 x 800 points at 3 (fbwidth=1080 fbheight=2400, a pixel of the picture for a pixel of the panel). The status bar of the
 * iPhone of about that width does for it, it goes by points: the fallback class answers its class methods as that
 * iPhone's does, and what is allocated of it is that iPhone's (the red bar is gone with this, 4 November; a hook on
 * +visualProviderSubclassForScreen:visualProviderInfo: alone left it).
 */
static Class status_bar_split;

static id
status_bar_fallback_alloc(id self __unused, SEL selector)
{
	static unsigned said;

	if (said++ < 2) {
		say("hakios: SpringBoard: the status bar's fallback asked for: %s it is\n", class_getName(status_bar_split));
	}
	return ((id (*)(Class, SEL))objc_msgSend)(status_bar_split, selector);
}

static id
status_bar_fallback_alloc_zone(id self __unused, SEL selector, void *zone)
{
	return ((id (*)(Class, SEL, void *))objc_msgSend)(status_bar_split, selector, zone);
}

static void
status_bar_fallback_is_split(void)
{
	Class fallback = objc_getClass("_UIStatusBarVisualProvider_Fallback");
	/* (no UIScreen here: this runs in the library's constructor, before UIKit is up -- +[UIScreen mainScreen] asserted) */
	char args[1024] = "";
	size_t size = sizeof(args) - 1;
	const char *at;
	unsigned width = 1125;

	if (sysctlbyname("kern.bootargs", args, &size, NULL, 0) == 0 && (at = strstr(args, "fbwidth=")) != NULL) {
		width = (unsigned)atoi(at + 8);
	}
	status_bar_split = objc_getClass(width == 1080 ? "_UIStatusBarVisualProvider_Split1080" : "_UIStatusBarVisualProvider_Split1125");
	if (fallback == NULL || status_bar_split == NULL) {
		say("hakios: SpringBoard: no status bar fallback or split provider class (%p %p)\n", (void *)fallback, (void *)status_bar_split);
		return;
	}
	/* the class methods from the split provider up to what the two have in common, the nearest last to win */
	Class chain[8];
	unsigned depth = 0, moved = 0;

	for (Class c = status_bar_split; c != NULL && depth < 8; c = class_getSuperclass(c)) {
		bool common = false;

		for (Class f = fallback; f != NULL; f = class_getSuperclass(f)) {
			common = common || f == c;
		}
		if (common) {
			say("hakios: SpringBoard: the status bar's providers have %s in common, the fallback's parent is %s\n", class_getName(c),
			    class_getName(class_getSuperclass(fallback)));
			break;
		}
		chain[depth++] = c;
	}
	while (depth-- > 0) {
		unsigned count = 0;
		Method *methods = class_copyMethodList(object_getClass(chain[depth]), &count);

		for (unsigned i = 0; i < count; i++) {
			const char *name = sel_getName(method_getName(methods[i]));

			if (strcmp(name, "load") != 0 && strcmp(name, "initialize") != 0 && strcmp(name, "alloc") != 0 && strcmp(name, "allocWithZone:") != 0) {
				class_replaceMethod(object_getClass(fallback), method_getName(methods[i]), method_getImplementation(methods[i]),
				    method_getTypeEncoding(methods[i]));
				moved++;
			}
		}
		free(methods);
	}
	class_replaceMethod(object_getClass(fallback), sel_registerName("alloc"), (IMP)status_bar_fallback_alloc, "@16@0:8");
	class_replaceMethod(object_getClass(fallback), sel_registerName("allocWithZone:"), (IMP)status_bar_fallback_alloc_zone, "@24@0:8^v16");
	say("hakios: SpringBoard: the status bar's fallback provider is %s from now on (%u class methods)\n", class_getName(status_bar_split), moved);
}


static void
wallpaper_cache(void)
{
	char arguments[1024] = "";
	size_t size = sizeof(arguments) - 1;
	const char *argument;

	if (sysctlbyname("kern.bootargs", arguments, &size, NULL, 0) != 0 ||
	    (argument = strstr(arguments, "wallpaper_cache=1")) == NULL || (argument != arguments && argument[-1] != ' ')) {
		return;
	}
	dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 20 * NSEC_PER_SEC), dispatch_get_main_queue(), ^{
		wallpaper_cache_pass();
	});
}

/*
 * The switcher of running applications lays a wash of wallpaper over every card behind the front
 * one, above the dimming: -[SBAppSwitcherPageView _createOrDestroyWallpaperOverlayView] makes it,
 * PaperBoardUI fills it from the image provider of the wallpaper, and the result is drawn at about
 * fifteen per cent (the layer tree: SBWallpaperEffectView at opacity 0.1497 -> PBUIFakeBlurView ->
 * PBUIWallpaperView -> PBUISnapshotReplicaView -> a UIImageView).
 *
 * Here there is no picture of the wallpaper to put in it. The wallpaper itself is drawn live by
 * PosterBoard, in another process, and hosted into SpringBoard's layer tree; SpringBoard has no
 * bitmap of it, and nothing ever bakes one -- after three and a half minutes of an idle phone
 * /var/mobile/Library holds sixty directories and not one of them is PaperBoard, PosterBoard or
 * Wallpaper. So the provider hands over a placeholder: 846 x 1827 pixels of one colour,
 * (179, 77, 179), which CoreAnimation compresses to ASTC and draws over the two cards on the left
 * at 14.9 per cent. That is what made them purple instead of merely dimmed.
 *
 * The dimming itself is right and stays: two draws of a flat black at 11.4 per cent, which is the
 * shadow one expects to see. Only the wash is left out, because a wash of a colour that is not the
 * wallpaper's is worse than no wash at all. When something here can give PaperBoardUI a real
 * picture of the wallpaper, this hook is what should go -- and until then switcher_wallpaper=1
 * among the boot-args puts it back as Darwin asks for it, so that whoever works on the wallpaper can
 * see at once whether their picture arrives, without rebuilding an image to find out.
 */
static void (*original_switcher_wallpaper_overlay)(id self, SEL selector);

static void
switcher_wallpaper_overlay(id self, SEL selector)
{
	static int wanted = -1;         /* boot-arg switcher_wallpaper=1: have it back, placeholder and all */
	static unsigned told;

	if (wanted < 0) {
		char args[1024] = "";
		size_t size = sizeof(args) - 1;
		const char *at;

		wanted = sysctlbyname("kern.bootargs", args, &size, NULL, 0) == 0 &&
		    (at = strstr(args, "switcher_wallpaper=1")) != NULL && (at == args || at[-1] == ' ');
	}
	if (told++ == 0) {
		say("hakios: the switcher's wash of wallpaper is %s\n", wanted ?
		    "drawn as Darwin asks (switcher_wallpaper=1)" : "left out: there is no picture of the wallpaper for it");
	}
	if (wanted) {
		original_switcher_wallpaper_overlay(self, selector);
	}
}

static void
layer_filter(id filter, const char *what, int depth)
{
	static const char *const inputs[] = { "inputColorMatrix", "inputRadius", "inputAmount", "inputColor", "inputAngle",
		                              "inputPremultipliedValues", "inputNormalizeEdges", "inputReversed" };
	char line[1024];
	size_t n;

	if (!class_respondsToSelector(object_getClass(filter), sel_registerName("type"))) {
		say("hakios: layers%s: %*s  %s %s\n", layers_of, 2 * depth, "", what, text_of(filter));     /* a name alone */
		return;
	}
	n = (size_t)snprintf(line, sizeof(line), "%s %s \"%s\"%s", what, text_of(SEND(id, filter, "type")),
	    text_of(SEND(id, filter, "name")), SEND(BOOL, filter, "isEnabled") ? "" : " (disabled)");
	for (size_t i = 0; i < sizeof(inputs) / sizeof(inputs[0]) && n < sizeof(line); i++) {
		id key = SEND1(id, objc_getClass("NSString"), "stringWithUTF8String:", const char *, inputs[i]);
		id value = SEND1(id, filter, "valueForKey:", id, key);
		float m[20];

		if (value == NULL) {
			continue;
		}
		if (i == 0 && class_respondsToSelector(object_getClass(value), sel_registerName("CAColorMatrixValue"))) {
			SEND1(void, value, "getValue:", void *, m);
			n += (size_t)snprintf(line + n, sizeof(line) - n, " %s [%.3g %.3g %.3g %.3g %.3g | %.3g %.3g %.3g %.3g %.3g | "
			    "%.3g %.3g %.3g %.3g %.3g | %.3g %.3g %.3g %.3g %.3g]", inputs[i], m[0], m[1], m[2], m[3], m[4], m[5], m[6],
			    m[7], m[8], m[9], m[10], m[11], m[12], m[13], m[14], m[15], m[16], m[17], m[18], m[19]);
		} else {
			n += (size_t)snprintf(line + n, sizeof(line) - n, " %s %s", inputs[i], text_of(value));
		}
	}
	say("hakios: layers%s: %*s  %s\n", layers_of, 2 * depth, "", line);
}

static void
layer_line(id layer, const char *role, int depth)
{
	struct { double x, y, w, h; } frame = SEND(typeof(frame), layer, "frame");
	const char *class_name = object_getClassName(layer);
	id contents = SEND(id, layer, "contents"), filters = SEND(id, layer, "filters"), mask = SEND(id, layer, "mask");
	id compositing = SEND(id, layer, "compositingFilter"), sublayers = SEND(id, layer, "sublayers");
	id background = SEND(id, layer, "backgroundFilters");
	void *colour = SEND(void *, layer, "backgroundColor");
	char more[1024] = "";
	size_t n = 0;

	if (SEND(BOOL, layer, "isHidden")) {
		n += (size_t)snprintf(more + n, sizeof(more) - n, " HIDDEN");
	}
	if (contents != NULL) {
		id text = (id)CFCopyDescription((CFTypeRef)contents);
		const char *from = text_of(text);
		char flat[300];
		size_t k = 0;

		/*
		 * What a CGImage says about itself runs over several lines -- its colour space, how big
		 * it is, how its pixels are laid out -- and all of that is worth having on the one line,
		 * because the size and the colour space are the first things to look at when a picture
		 * comes out wrong. Every run of spaces and newlines becomes one space.
		 */
		while (from != NULL && *from != 0 && k + 1 < sizeof(flat)) {
			if (*from == ' ' || *from == '\n' || *from == '\t' || *from == '\r') {
				if (k > 0 && flat[k - 1] != ' ') {
					flat[k++] = ' ';
				}
				from++;
				continue;
			}
			flat[k++] = *from++;
		}
		flat[k] = 0;
		n += (size_t)snprintf(more + n, sizeof(more) - n, " contents %s", flat);
		CFRelease((CFTypeRef)text);
	}
	if (contents != NULL && class_respondsToSelector(object_getClass(layer), sel_registerName("contentsMultiplyColor")) &&
	    SEND(void *, layer, "contentsMultiplyColor") != NULL) {
		id text = (id)CFCopyDescription(SEND(void *, layer, "contentsMultiplyColor"));
		const char *numbers = strstr(text_of(text), "( ");

		n += (size_t)snprintf(more + n, sizeof(more) - n, " times %.40s", numbers ? numbers : "?");
		CFRelease((CFTypeRef)text);
	}
	if (colour != NULL) {
		id text = (id)CFCopyDescription(colour);
		const char *numbers = strstr(text_of(text), "( ");

		n += (size_t)snprintf(more + n, sizeof(more) - n, " colour %.40s", numbers ? numbers : "?");
		CFRelease((CFTypeRef)text);
	}
	if (strcmp(class_name, "CAPortalLayer") == 0) {
		n += (size_t)snprintf(more + n, sizeof(more) - n, " PORTAL of %p%s%s", (void *)SEND(id, layer, "sourceLayer"),
		    SEND(BOOL, layer, "hidesSourceLayer") ? " (hides it)" : "", SEND(BOOL, layer, "matchesOpacity") ? " (its opacity)" : "");
	} else if (strcmp(class_name, "CABackdropLayer") == 0) {
		n += (size_t)snprintf(more + n, sizeof(more) - n, " BACKDROP group \"%s\" scale %g%s", text_of(SEND(id, layer, "groupName")),
		    SEND(double, layer, "scale"), SEND(BOOL, layer, "captureOnly") ? " (capture only)" : "");
	} else if (strcmp(class_name, "CAGradientLayer") == 0) {
		struct { double x, y; } from = SEND(typeof(from), layer, "startPoint"), to = SEND(typeof(to), layer, "endPoint");
		id colours = SEND(id, layer, "colors");

		n += (size_t)snprintf(more + n, sizeof(more) - n, " GRADIENT %s from %g,%g to %g,%g at %.40s:", text_of(SEND(id, layer, "type")),
		    from.x, from.y, to.x, to.y, text_of(SEND(id, layer, "locations")));
		for (long i = 0; colours != NULL && i < SEND(long, colours, "count") && n < sizeof(more); i++) {
			id text = (id)CFCopyDescription((CFTypeRef)SEND1(id, colours, "objectAtIndex:", long, i));
			const char *numbers = strstr(text_of(text), "( ");

			n += (size_t)snprintf(more + n, sizeof(more) - n, " %.30s", numbers ? numbers : "?");
			CFRelease((CFTypeRef)text);
		}
	} else if (strcmp(class_name, "CAShapeLayer") == 0) {
		void *stroke = SEND(void *, layer, "strokeColor"), *fill = SEND(void *, layer, "fillColor");
		id text_stroke = stroke ? (id)CFCopyDescription(stroke) : NULL, text_fill = fill ? (id)CFCopyDescription(fill) : NULL;
		const char *ns = text_stroke ? strstr(text_of(text_stroke), "( ") : NULL, *nf = text_fill ? strstr(text_of(text_fill), "( ") : NULL;

		n += (size_t)snprintf(more + n, sizeof(more) - n, " SHAPE line %g stroke %.30s fill %.30s ends %g-%g", SEND(double, layer,
		    "lineWidth"), ns ? ns : "-", nf ? nf : "-", SEND(double, layer, "strokeStart"), SEND(double, layer, "strokeEnd"));
		if (text_stroke != NULL) {
			CFRelease((CFTypeRef)text_stroke);
		}
		if (text_fill != NULL) {
			CFRelease((CFTypeRef)text_fill);
		}
	} else if (strcmp(class_name, "CALayerHost") == 0) {
		n += (size_t)snprintf(more + n, sizeof(more) - n, " HOST of context %#x%s%s", SEND(unsigned, layer, "contextId"),
		    SEND(BOOL, layer, "inheritsSecurity") ? " (inherits security)" : "",
		    SEND(BOOL, layer, "rendersAsynchronously") ? " (asynchronously)" : "");
	}
	{
		/* the view a layer belongs to, which is the only thing that names a layer UIKit left
		   unnamed -- and the switcher's wash of wallpaper is such a layer */
		id delegate = SEND(id, layer, "delegate");

		if (delegate != NULL) {
			n += (size_t)snprintf(more + n, sizeof(more) - n, " of %s", object_getClassName(delegate));
		}
	}
	{
		id keys = SEND(id, layer, "animationKeys");

		if (SEND(BOOL, layer, "shouldRasterize")) {
			n += (size_t)snprintf(more + n, sizeof(more) - n, " RASTERIZED");
		}
		for (long i = 0; keys != NULL && i < SEND(long, keys, "count") && n < sizeof(more); i++) {
			n += (size_t)snprintf(more + n, sizeof(more) - n, "%s%s", i == 0 ? " ANIMATIONS " : ",",
			    text_of(SEND1(id, keys, "objectAtIndex:", long, i)));
		}
	}
	say("hakios: layers%s: %*s%s%s %p \"%s\" %g,%g %gx%g opacity %g%s\n", layers_of, 2 * depth, "", role, class_name, (void *)layer,
	    text_of(SEND(id, layer, "name")), frame.x, frame.y, frame.w, frame.h, (double)SEND(float, layer, "opacity"), more);
	for (long i = 0; filters != NULL && i < SEND(long, filters, "count"); i++) {
		layer_filter(SEND1(id, filters, "objectAtIndex:", long, i), "filter", depth);
	}
	for (long i = 0; background != NULL && i < SEND(long, background, "count"); i++) {
		layer_filter(SEND1(id, background, "objectAtIndex:", long, i), "background filter", depth);
	}
	if (compositing != NULL) {
		layer_filter(compositing, "compositing filter", depth);
	}
	if (mask != NULL) {
		layer_line(mask, "MASK ", depth + 1);
	}
	for (long i = 0; sublayers != NULL && i < SEND(long, sublayers, "count"); i++) {
		layer_line(SEND1(id, sublayers, "objectAtIndex:", long, i), "", depth + 1);
	}
}

/* Every WKWebView under a view: whether WebKit takes it for one in the background, its web process and whether that answers. */
static void
web_views(id view, int depth)
{
	Class web = objc_getClass("WKWebView");
	id subviews;
	bool is_web = false;

	if (view == NULL || depth > 40) {
		return;
	}

	for (Class c = object_getClass(view); web != NULL && c != NULL && !is_web; c = class_getSuperclass(c)) {
		is_web = c == web;
	}
	if (is_web) {
		SEL background = sel_registerName("_isBackground"), pid = sel_registerName("_webProcessIdentifier");
		SEL responsive = sel_registerName("_webProcessIsResponsive");

		say("hakios: layers%s: a WKWebView %p: in the background %s, web process %d, responsive %s, in a window %s, hidden %s\n",
		    layers_of, (void *)view, class_respondsToSelector(object_getClass(view), background) ?
		    (SEND(BOOL, view, "_isBackground") ? "YES" : "no") : "?", class_respondsToSelector(object_getClass(view), pid) ?
		    SEND(int, view, "_webProcessIdentifier") : -1, class_respondsToSelector(object_getClass(view), responsive) ?
		    (SEND(BOOL, view, "_webProcessIsResponsive") ? "yes" : "NO") : "?", SEND(id, view, "window") ? "yes" : "NO",
		    SEND(BOOL, view, "isHidden") ? "YES" : "no");
	}
	subviews = SEND(id, view, "subviews");
	for (long i = 0; subviews != NULL && i < SEND(long, subviews, "count"); i++) {
		web_views(SEND1(id, subviews, "objectAtIndex:", long, i), depth + 1);
	}
}

static void
hk_windows_summary(const char *tag)
{
	Class window = objc_getClass("UIWindow");
	SEL all = sel_registerName("allWindowsIncludingInternalWindows:onlyVisibleWindows:");
	id windows = window && class_getClassMethod(window, all) ? ((id (*)(Class, SEL, BOOL, BOOL))objc_msgSend)(window, all, 1, 1) : NULL;
	id screen = SEND(id, objc_getClass("UIScreen"), "mainScreen");
	struct { double x, y, w, h; } sb = screen && RESPONDS(screen, "bounds") ?
	    SEND(typeof(sb), screen, "bounds") : (typeof(sb)){ 0, 0, -1, -1 };
	double sc = screen && RESPONDS(screen, "scale") ? SEND(double, screen, "scale") : -1.0;
	long cnt = windows ? SEND(long, windows, "count") : 0L;

	say("hakios: wins(%s): %ld visible windows | mainScreen=%.0fx%.0f@%.1fx\n",
	    tag, cnt, sb.w, sb.h, sc);
	for (long i = 0; i < cnt && i < 24; i++) {
		id w = SEND1(id, windows, "objectAtIndex:", long, i);
		struct { double x, y, w, h; } fr = RESPONDS(w, "frame") ?
		    SEND(typeof(fr), w, "frame") : (typeof(fr)){ 0, 0, 0, 0 };
		double lvl = RESPONDS(w, "windowLevel") ? SEND(double, w, "windowLevel") : -1.0;
		BOOL uie = RESPONDS(w, "isUserInteractionEnabled") ? SEND(BOOL, w, "isUserInteractionEnabled") : NO;
		BOOL key = RESPONDS(w, "isKeyWindow") ? SEND(BOOL, w, "isKeyWindow") : NO;
		double alpha = RESPONDS(w, "alpha") ? SEND(double, w, "alpha") : -1.0;
		id rvc = RESPONDS(w, "rootViewController") ? SEND(id, w, "rootViewController") : NULL;
		say("hakios: wins(%s)[%ld]: %s lvl=%.1f frame=(%.0f,%.0f %.0fx%.0f) uie=%d key=%d alpha=%.2f rvc=%s\n",
		    tag, i, object_getClassName(w), lvl, fr.x, fr.y, fr.w, fr.h,
		    uie ? 1 : 0, key ? 1 : 0, alpha, rvc ? object_getClassName(rvc) : "-");
	}
}

static void
layers(void)
{
	Class window = objc_getClass("UIWindow");
	SEL all = sel_registerName("allWindowsIncludingInternalWindows:onlyVisibleWindows:");
	id windows = window && class_getClassMethod(window, all) ? ((id (*)(Class, SEL, BOOL, BOOL))objc_msgSend)(window, all, 1, 1) : NULL;
	id application = SEND(id, objc_getClass("UIApplication"), "sharedApplication");
	id authentication = application && class_respondsToSelector(object_getClass(application),
	    sel_registerName("authenticationController")) ? SEND(id, application, "authenticationController") : NULL;

	say("hakios: layers%s: %ld windows\n", layers_of, windows ? SEND(long, windows, "count") : 0L);
	if (authentication != NULL) {
		say("hakios: layers: the user is %sauthenticated, %s passcode, the display %sin secure mode\n",
		    !RESPONDS(authentication, "isAuthenticated") ? "?" : SEND(BOOL, authentication, "isAuthenticated") ? "" : "NOT ",
		    !RESPONDS(authentication, "hasPasscodeSet") ? "?" : SEND(BOOL, authentication, "hasPasscodeSet") ? "a" : "no",
		    /* OS 26: SBFUserAuthenticationController no longer implements -inSecureDisplayMode (SIGABRT). */
		    !RESPONDS(authentication, "inSecureDisplayMode") ? "? " : SEND(BOOL, authentication, "inSecureDisplayMode") ? "" : "not ");
	}
	for (long i = 0; windows != NULL && i < SEND(long, windows, "count"); i++) {
		id w = SEND1(id, windows, "objectAtIndex:", long, i);
		id scene = class_respondsToSelector(object_getClass(w), sel_registerName("windowScene")) ? SEND(id, w, "windowScene") : NULL;
		id context = class_respondsToSelector(object_getClass(w), sel_registerName("_boundContext")) ? SEND(id, w, "_boundContext") : NULL;

		say("hakios: layers%s: window %s level %g, context %#x (%ssecure, %u commits), scene %s (activation state %ld)\n",
		    layers_of, object_getClassName(w), SEND(double, w, "windowLevel"), context ? SEND(unsigned, context, "contextId") : 0,
		    context && SEND(BOOL, context, "isSecure") ? "" : "not ", context ? (unsigned)SEND(unsigned long long, context, "commitId") : 0,
		    scene ? text_of(SEND(id, scene, "_persistenceIdentifier")) : "none", scene ? SEND(long, scene, "activationState") : -1L);
		layer_line(SEND(id, w, "layer"), "", 1);
	}
	if (application != NULL) {
		say("hakios: layers%s: the application's state %ld (0 active, 1 inactive, 2 in the background)\n", layers_of,
		    SEND(long, application, "applicationState"));
	}
	for (long i = 0; windows != NULL && i < SEND(long, windows, "count"); i++) {
		web_views(SEND1(id, windows, "objectAtIndex:", long, i), 0);
	}
	say("hakios: layers%s: end\n", layers_of);
}

/*
 * The switcher of running applications, on the notification com.hakios.switcher (rwtouch notify).
 * A drag up from the bottom edge is the way to it on a phone, but the touches a script puts in do
 * not reach Darwin's system gestures -- nothing comes of such a drag, not even going home -- and two
 * presses of the home button only go home (there is no home button on a phone of this shape, and
 * what is sent as one goes home and no more). SpringBoard opens it itself for anything that is
 * not a gesture (a hardware keyboard, accessibility): SBMainSwitcherControllerCoordinator, which
 * is one for the whole program, takes "activate the main switcher not interactively, from this
 * source". The source is an analytics label; zero is "none", which is what the ones that have no
 * gesture behind them pass.
 * As it stands this is not enough: with three applications running it answers that it took the
 * request (source 0, animated and not animated alike) and the screen does not change -- the
 * application in front stays, and SpringBoard says nothing more. So the switcher still cannot be
 * reached from a script; what is left to try is the transition with a window scene
 * (_activateSwitcherValidatorWithEventLabel:animated:windowScene:), which is what its own
 * gestures use.
 */
static void
switcher(void)
{
	Class coordinator = objc_getClass("SBMainSwitcherControllerCoordinator");
	SEL activate = sel_registerName("activateMainSwitcherNoninteractivelyWithSource:animated:");
	id shared = coordinator != NULL ? SEND(id, coordinator, "sharedInstance") : NULL;
	Method method = shared != NULL ? class_getInstanceMethod(object_getClass(shared), activate) : NULL;

	if (method == NULL) {
		say("hakios: the switcher: %s has no %s\n",
		    coordinator != NULL ? "SBMainSwitcherControllerCoordinator" : "nothing", sel_getName(activate));
		return;
	}
	say("hakios: the switcher: opening it (%s, %s)\n", object_getClassName(shared),
	    method_getTypeEncoding(method) != NULL ? method_getTypeEncoding(method) : "?");
	/*
	 * It answers whether it took the request. The source is an analytics label and not every one
	 * of them is allowed from every state, so they are tried in turn until one is taken.
	 */
	/*
	 * Not animated: the animated one is taken and then nothing comes of it -- the transition it
	 * starts is the gesture's to carry, and there is no gesture here.
	 */
	for (long source = 0; source < 10; source++) {
		BOOL taken = ((BOOL (*)(id, SEL, long, BOOL))objc_msgSend)(shared, activate, source, NO);

		say("hakios: the switcher: from source %ld: %s\n", source, taken ? "taken" : "refused");
		if (taken) {
			return;
		}
	}
}

/*
 * Control Center's glyphs whole from its first frames. Its modules and their parts fade in as it
 * comes down: opacity animations, mostly springs that take up to a second to settle at 1. While a
 * layer's opacity is below 1, the window server's OpenGL ES renderer draws the vibrant glyphs in it
 * from a flattened copy that lacks the strokes composited against what is behind them, and draws them
 * whole only at full opacity: the strokes of the media controls, orientation lock, screen mirroring
 * and Focus came in only when the springs had settled, at the end of the presentation. (On an iPhone
 * they are whole all along.) So in Control Center's window an opacity animation is replaced with an
 * eased-out fade of cc_fade=MS between the same values: the modules still fade in and out, and are at
 * full opacity, glyphs whole, after a few frames. Off by default (Darwin's own animations stay as they
 * are; the real fix belongs in the drawing, not in the animations): a workaround, for checks only.
 */
#define CC_FADE_MS      0
static void (*original_add_animation_cc)(id self, SEL selector, id animation, id key);
static double cc_fade_s = CC_FADE_MS / 1000.0;
static unsigned cc_fades;

static bool
in_control_center(id layer)
{
	for (int depth = 0; layer != NULL && depth < 64; depth++) {
		id delegate = SEND(id, layer, "delegate");

		if (delegate != NULL && strcmp(object_getClassName(delegate), "SBControlCenterWindow") == 0) {
			return true;
		}
		layer = SEND(id, layer, "superlayer");
	}
	return false;
}

static void
add_animation_cc(id self, SEL selector, id animation, id key)
{
	Class basic = objc_getClass("CABasicAnimation");
	id path = animation != NULL && class_respondsToSelector(object_getClass(animation), sel_registerName("keyPath")) ?
	    SEND(id, animation, "keyPath") : NULL;

	if (path != NULL && strcmp(text_of(path), "opacity") == 0 &&
	    class_respondsToSelector(object_getClass(animation), sel_registerName("fromValue")) && in_control_center(self)) {
		id fade = SEND1(id, basic, "animationWithKeyPath:", id, path);
		id ease = SEND1(id, objc_getClass("CAMediaTimingFunction"), "functionWithName:", id,
		    SEND1(id, objc_getClass("NSString"), "stringWithUTF8String:", const char *, "easeOut"));

		SEND1(void, fade, "setFromValue:", id, SEND(id, animation, "fromValue"));
		SEND1(void, fade, "setToValue:", id, SEND(id, animation, "toValue"));
		SEND1(void, fade, "setByValue:", id, SEND(id, animation, "byValue"));
		SEND1(void, fade, "setAdditive:", BOOL, SEND(BOOL, animation, "isAdditive"));
		SEND1(void, fade, "setBeginTime:", double, SEND(double, animation, "beginTime"));
		SEND1(void, fade, "setFillMode:", id, SEND(id, animation, "fillMode"));
		SEND1(void, fade, "setRemovedOnCompletion:", BOOL, SEND(BOOL, animation, "isRemovedOnCompletion"));
		SEND1(void, fade, "setDelegate:", id, SEND(id, animation, "delegate"));
		SEND1(void, fade, "setDuration:", double, cc_fade_s);
		SEND1(void, fade, "setTimingFunction:", id, ease);
		if (cc_fades++ < 3) {
			say("hakios: Control Center: an opacity animation of %.3f s (%s) made a fade of %.3f s\n",
			    SEND(double, animation, "duration"), object_getClassName(animation), cc_fade_s);
		}
		animation = fade;
	}
	original_add_animation_cc(self, selector, animation, key);
}

static void
control_center_fades(const char *arguments)
{
	const char *setting = strstr(arguments, "cc_fade=");
	Method add = class_getInstanceMethod(objc_getClass("CALayer"), sel_registerName("addAnimation:forKey:"));

	if (setting != NULL) {
		cc_fade_s = atof(setting + 8) / 1000.0;
	}
	if (cc_fade_s <= 0 || add == NULL) {
		return;
	}
	original_add_animation_cc = (void (*)(id, SEL, id, id))method_getImplementation(add);
	method_setImplementation(add, (IMP)add_animation_cc);
}

/*
 * The frame rates SpringBoard's display links ask for. After a page of the home screen settles, something of
 * SpringBoard's goes on drawing at exactly 30 a second for most of a second (its run loop and the window server's
 * frames 33.3 ms apart, tl: a and tl: g). It is UIKit's: the display link of UIViewInProcessAnimationManager, which
 * runs the animations done in the application's own process, asks for 20..30. With dl_max=1 (the default) the rates
 * asked of that one are dropped and it runs at the panel's rate; on an iPhone with ProMotion the lower rate saves
 * power, here the panel refreshes at 120 whatever is drawn. The other display links keep what they ask (the clock's
 * 10 and 60, the motion effects' 32): run at 120 they woke SpringBoard six times as often for nothing.
 * With touch_lat=1 every display link made and every rate asked of one is said ("hakios: display link ...").
 */
typedef struct {
	float minimum, maximum, preferred;
} frame_rate_range;

static id (*original_display_link_with)(id self, SEL selector, id target, SEL action);
static void (*original_set_fps)(id self, SEL selector, long fps);
static void (*original_set_range)(id self, SEL selector, frame_rate_range range);
static bool dl_say, dl_max = true;
static unsigned dl_said;
#define DL_SAY_MAX 300
#define DL_FULL_FOR "UIViewInProcessAnimationManager"
static char dl_full;                    /* the key of the mark a display link made for DL_FULL_FOR carries */

/* (a mark on the link itself: UIKit makes one of these for every animation, and a list of them filled up at once) */
static bool
full_rate(id link)
{
	return dl_max && objc_getAssociatedObject(link, &dl_full) != NULL;
}

static const char *
caller(const void *address, char *buffer, size_t size)
{
	Dl_info info;
	const char *image;

	if (dladdr(address, &info) == 0 || info.dli_fname == NULL) {
		snprintf(buffer, size, "%p", address);
		return buffer;
	}
	image = strrchr(info.dli_fname, '/') ? strrchr(info.dli_fname, '/') + 1 : info.dli_fname;
	snprintf(buffer, size, "%s+%#lx", image, (unsigned long)((uintptr_t)address - (uintptr_t)info.dli_fbase));
	return buffer;
}

static id
display_link_with(id self, SEL selector, id target, SEL action)
{
	id link = original_display_link_with(self, selector, target, action);
	char who[256];

	if (link != NULL && target != NULL && strcmp(object_getClassName(target), DL_FULL_FOR) == 0) {
		objc_setAssociatedObject(link, &dl_full, (id)kCFBooleanTrue, OBJC_ASSOCIATION_ASSIGN);
	}
	if (dl_say && dl_said++ < DL_SAY_MAX) {
		say("hakios: display link %p made for -[%s %s] by %s\n", (void *)link, target ? object_getClassName(target) : "nil",
		    action ? sel_getName(action) : "", caller(__builtin_return_address(0), who, sizeof(who)));
	}
	return link;
}

static void
set_fps(id self, SEL selector, long fps)
{
	char who[256];

	if (dl_say && dl_said++ < DL_SAY_MAX) {
		say("hakios: display link %p asked for %ld a second%s by %s\n", (void *)self, fps, full_rate(self) ? " (dropped)" : "",
		    caller(__builtin_return_address(0), who, sizeof(who)));
	}
	original_set_fps(self, selector, full_rate(self) ? 0 : fps);
}

static void
set_range(id self, SEL selector, frame_rate_range range)
{
	char who[256];

	if (dl_say && dl_said++ < DL_SAY_MAX) {
		say("hakios: display link %p asked for %.0f..%.0f, %.0f a second%s by %s\n", (void *)self, range.minimum,
		    range.maximum, range.preferred, full_rate(self) ? " (dropped)" : "", caller(__builtin_return_address(0), who, sizeof(who)));
	}
	if (full_rate(self)) {
		range = (frame_rate_range){ 0, 0, 0 };
	}
	original_set_range(self, selector, range);
}

static bool
boot_arg(const char *arguments, const char *name)
{
	const char *at = strstr(arguments, name);

	return at != NULL && (at == arguments || at[-1] == ' ');
}

/*
 * The animations SpringBoard hands the window server (an application opening from its icon and closing to it, the
 * home screen coming back, folders): the window server moves them at the rate each asks for (CAAnimation's
 * preferredFrameRateRange). Through Metal (METAL_PLUGIN=ca) it keeps to that, and what asks for nothing went at 24 a
 * second -- frames exactly 41.7 ms apart with the GPU 0.3 ms busy each; through OpenGL ES it did not. With anim_max=1
 * every animation added to a layer of SpringBoard's asks for 80..120 (a copy of it: one already added is read-only,
 * and setting it raised). touch_lat=1 says the first ones and what they asked.
 */
static void (*original_add_animation)(id self, SEL selector, id animation, id key);
static unsigned anim_said;

static void
add_animation_full_rate(id self, SEL selector, id animation, id key)
{
	SEL range_of = sel_registerName("preferredFrameRateRange"), set_range_of = sel_registerName("setPreferredFrameRateRange:");

	if (animation != NULL && class_respondsToSelector(object_getClass(animation), set_range_of)) {
		frame_rate_range asked = ((frame_rate_range (*)(id, SEL))objc_msgSend)(animation, range_of);

		if (dl_say && anim_said++ < 40) {
			say("hakios: animation %s (%s) asked for %.0f..%.0f, %.0f a second\n", object_getClassName(animation),
			    key != NULL ? text_of(key) : "", asked.minimum, asked.maximum, asked.preferred);
		}
		if (asked.maximum == 0 || asked.maximum < 120 || asked.minimum < 80) {
			id copy = SEND(id, animation, "copy");

			((void (*)(id, SEL, frame_rate_range))objc_msgSend)(copy, set_range_of, (frame_rate_range){ 80, 120, 120 });
			original_add_animation(self, selector, copy, key);
			SEND(void, copy, "release");
			return;
		}
	}
	original_add_animation(self, selector, animation, key);
}

static void
animation_rates(const char *arguments)
{
	Method add = class_getInstanceMethod(objc_getClass("CALayer"), sel_registerName("addAnimation:forKey:"));

	if (!boot_arg(arguments, "anim_max=1") || add == NULL) {
		return;
	}
	original_add_animation = (void (*)(id, SEL, id, id))method_setImplementation(add, (IMP)add_animation_full_rate);
	say("hakios: SpringBoard's animations ask for 80..120 a second (anim_max=1)\n");
}

static void
display_link_rates(void)
{
	char arguments[1024] = "";
	size_t size = sizeof(arguments) - 1;
	Class link = objc_getClass("CADisplayLink");
	Method made, fps, range;

	if (link == NULL || sysctlbyname("kern.bootargs", arguments, &size, NULL, 0) != 0) {
		return;
	}
	dl_say = boot_arg(arguments, "touch_lat=1");
	dl_max = !boot_arg(arguments, "dl_max=0");
	animation_rates(arguments);
	if (!dl_say && !dl_max) {
		return;
	}
	if ((made = class_getClassMethod(link, sel_registerName("displayLinkWithTarget:selector:"))) != NULL) {
		original_display_link_with = (id (*)(id, SEL, id, SEL))method_setImplementation(made, (IMP)display_link_with);
	}
	if ((fps = class_getInstanceMethod(link, sel_registerName("setPreferredFramesPerSecond:"))) != NULL) {
		original_set_fps = (void (*)(id, SEL, long))method_setImplementation(fps, (IMP)set_fps);
	}
	if ((range = class_getInstanceMethod(link, sel_registerName("setPreferredFrameRateRange:"))) != NULL) {
		original_set_range = (void (*)(id, SEL, frame_rate_range))method_setImplementation(range, (IMP)set_range);
	}
	say("hakios: display links: made %s, fps %s, range %s%s\n", made ? "ok" : "NO", fps ? "ok" : "NO", range ? "ok" : "NO",
	    dl_max ? "; " DL_FULL_FOR "'s at the panel's rate (dl_max=1)" : "");
}

/*
 * Boot-args ax_rt=0|1 and ax_rm=0|1: Settings' Reduce Transparency and Reduce Motion, set as SpringBoard starts
 * (libAccessibility's own setters, which keep them in its preferences as Settings does). Without them nothing is
 * set. Reduce Transparency puts plain colours where CoreAnimation would blur what is behind (the dock, folders, an
 * application opening over the home screen): the blurs are what the GPU spends most of an application's opening on.
 */
static void
accessibility_settings(void)
{
	char arguments[1024] = "";
	size_t size = sizeof(arguments) - 1;
	static const struct {
		const char *arg, *setter, *what;
	} settings[] = {
		{ "ax_rt=", "_AXSSetEnhanceBackgroundContrastEnabled", "Reduce Transparency" },
		{ "ax_rm=", "_AXSSetReduceMotionEnabled", "Reduce Motion" },
	};
	const char *seed_marker = "/private/var/mobile/Library/Preferences/.hakios-ax-seeded";
	struct stat mst;
	bool need_default_seed = (stat(seed_marker, &mst) != 0);
	bool did_seed = false;
	void *library = NULL;

	(void)sysctlbyname("kern.bootargs", arguments, &size, NULL, 0);
	for (size_t i = 0; i < sizeof(settings) / sizeof(settings[0]); i++) {
		const char *at = strstr(arguments, settings[i].arg);
		bool has_explicit = (at != NULL && (at == arguments || at[-1] == ' '));
		Boolean target_on = true;
		void (*set)(Boolean);

		if (has_explicit) {
			target_on = atoi(at + strlen(settings[i].arg)) != 0;
		} else if (!need_default_seed) {
			continue;
		}
		if (library == NULL && (library = dlopen("/usr/lib/libAccessibility.dylib", RTLD_NOW)) == NULL) {
			say("hakios: %s: no libAccessibility\n", settings[i].what);
			continue;
		}
		if ((set = (void (*)(Boolean))dlsym(library, settings[i].setter)) == NULL) {
			say("hakios: %s: no %s in libAccessibility\n", settings[i].what, settings[i].setter);
			continue;
		}
		set(target_on);
		did_seed = true;
		say("hakios: %s %s (%s)\n", settings[i].what, target_on ? "on" : "off",
		    has_explicit ? "boot-arg" : "default-seed");
	}
	if (need_default_seed && did_seed) {
		int fd = open(seed_marker, O_WRONLY | O_CREAT | O_TRUNC, 0644);
		if (fd >= 0) {
			(void)write(fd, "1\n", 2);
			close(fd);
		}
	}
}

/*
 * Open the tweak loader of the package manager's prefix, when there is one. Nothing here depends on
 * it: without a prefix (or without ElleKit in it) the file is not there and this does nothing.
 */
#define SAPPHIRE_TWEAK_LOADER  "/var/jb/usr/lib/TweakLoader.dylib"
#define HAKIOS_TWEAK_LOADER    "/redwood/lib/libhakios.tweaks.dylib"

static void
load_tweaks(void)
{
	struct stat st;
	const char *loader = access(HAKIOS_TWEAK_LOADER, R_OK) == 0 ? HAKIOS_TWEAK_LOADER : SAPPHIRE_TWEAK_LOADER;

	if (stat("/var/jb/usr/lib/TweakInject", &st) != 0 || access("/var/jb/var/sapphire-notweaks", F_OK) == 0) {
		return;                 /* no package manager's prefix here, or tweaks disabled */
	}
	/* If glload already loaded TweakLoader, RTLD_NOLOAD finds it and avoids a duplicate load */
	if (dlopen(SAPPHIRE_TWEAK_LOADER, RTLD_NOLOAD | RTLD_LAZY) != NULL) {
		return;
	}
	if (dlopen(loader, RTLD_NOW | RTLD_GLOBAL) == NULL) {
		say("hakios: the tweak loader %s: %s\n", loader, dlerror());
	} else {
		say("hakios: tweaks: %s opened\n", loader);
	}
}

/*
 * Boot-arg caenv=NAME=VALUE: CoreAnimation's switches here as in the window server (inject.c), set before QuartzCore
 * reads them. The ones that hold the frame rate back (CA_MINIMUM_FRAME_DURATION and its kind) are read by the
 * process that animates as well as by the one that composes, and SpringBoard animates the home screen.
 */
static void
caenv(void)
{
	char arguments[1024] = "";
	size_t size = sizeof(arguments) - 1;

	if (sysctlbyname("kern.bootargs", arguments, &size, NULL, 0) != 0) {
		return;
	}
	for (const char *argument = arguments; (argument = strstr(argument, "caenv=")) != NULL; argument += 6) {
		char setting[128];
		size_t length = strcspn(argument + 6, " ");
		char *equals;

		if ((argument != arguments && argument[-1] != ' ') || length == 0 || length >= sizeof(setting)) {
			continue;
		}
		memcpy(setting, argument + 6, length);
		setting[length] = 0;
		if ((equals = strchr(setting, '=')) != NULL) {
			*equals = 0;
			/* a fraction is written 0p25: the boot-arguments lose what follows a "." of a number (0.008 came as 0) */
			for (char *point = equals + 1; *point != 0; point++) {
				if (*point == 'p' && point > equals + 1 && point[-1] >= '0' && point[-1] <= '9' && point[1] >= '0' && point[1] <= '9') {
					*point = '.';
					break;
				}
			}
			setenv(setting, equals + 1, 1);
			say("hakios: caenv: %s=%s for SpringBoard\n", setting, equals + 1);
		}
	}
}

/*
 * Cold-boot safe SpringBoard / CoreAnimation hook orchestration:
 *
 * On cold first boot of iPadOS 26.1 off UFS HFS+ before page-cache warm-up (or when
 * inject_sb.dylib is loaded early via DYLD_INSERT_LIBRARIES / glload before QuartzCore,
 * UIKitCore, SpringBoard, SplashBoard, and CoverSheet finish mapping and realizing their
 * Objective-C classes), target frameworks can appear well past 5 seconds.
 *
 * - Constructor immediately installs any framework groups already mapped (0 ms on warm boot).
 * - _dyld_register_func_for_add_image() inspects Mach-O LC_ID_DYLIB headers directly in memory
 *   (calling ZERO dlopen/dladdr/ObjC APIs while dyld4 holds its non-recursive loader lock) and
 *   signals g_wait_cond so the worker wakes immediately once dyld releases its lock.
 * - Background worker thread falls back to adaptive polling for up to 60 s: 10 ms for the first
 *   5 s (and 200 ms after target image loads), then 50 ms from 5 s up to 60 s so CPU/UFS I/O
 *   is never wasted during slow cold boots.
 * - g_install_mutex + per-group flags + pthread_once_t guarantee every hook group and every
 *   dlopen-bearing one-shot setup (libAccessibility, TweakLoader) runs at most once.
 */
#define HAKIOS_FAST_WINDOW_NS   (5ULL * 1000000000ULL)
#define HAKIOS_TIMEOUT_NS       (60ULL * 1000000000ULL)
#define HAKIOS_FAST_POLL_NS     (10ULL * 1000000ULL)
#define HAKIOS_SLOW_POLL_NS     (50ULL * 1000000ULL)
#define HAKIOS_IMAGE_BURST_NS   (200ULL * 1000000ULL)

static pthread_mutex_t g_install_mutex = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t g_wait_mutex = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_wait_cond = PTHREAD_COND_INITIALIZER;
static pthread_once_t g_ctor_once = PTHREAD_ONCE_INIT;
static pthread_once_t g_tb_once = PTHREAD_ONCE_INIT;
static pthread_once_t g_runtime_once = PTHREAD_ONCE_INIT;
static mach_timebase_info_data_t g_hook_tb;
static uint64_t g_init_start_ns;

static _Atomic uint32_t g_all_hooks_done = 0;
static _Atomic uint32_t g_image_wakeup = 0;
static _Atomic uint64_t g_last_image_ns = 0;

static bool g_slide_ready;
static bool g_hooked_quartzcore;
static bool g_hooked_uikit;
static bool g_hooked_springboard;
static bool g_hooked_splashboard;
static bool g_hooked_coversheet;

static void
hakios_init_timebase_once(void)
{
	mach_timebase_info(&g_hook_tb);
	if (g_hook_tb.denom == 0) {
		g_hook_tb.numer = 1;
		g_hook_tb.denom = 1;
	}
}

static uint64_t
hakios_mono_ns(void)
{
	if (g_hook_tb.denom == 0) {
		pthread_once(&g_tb_once, hakios_init_timebase_once);
	}
	return (uint64_t)(((__uint128_t)mach_absolute_time() * g_hook_tb.numer) / g_hook_tb.denom);
}

/*
 * Pure read-only Mach-O LC_ID_DYLIB header check safe inside _dyld_register_func_for_add_image
 * while dyld4 holds its internal loader lock (no dlopen, dladdr, _dyld_get_image_name, or ObjC).
 */
static bool
hakios_is_target_image(const struct mach_header *header)
{
	if (header == NULL || header->magic != MH_MAGIC_64) {
		return false;
	}
	if (header->filetype == MH_EXECUTE) {
		return true;
	}
	if (header->ncmds == 0 || header->sizeofcmds > 0x40000U) {
		return false;
	}
	const uint8_t *base = (const uint8_t *)header + sizeof(struct mach_header_64);
	const uint8_t *end = base + header->sizeofcmds;
	const uint8_t *p = base;

	for (uint32_t i = 0; i < header->ncmds && p + sizeof(struct load_command) <= end; i++) {
		const struct load_command *lc = (const struct load_command *)p;

		if (lc->cmdsize < sizeof(struct load_command) || p + lc->cmdsize > end) {
			break;
		}
		if (lc->cmd == LC_ID_DYLIB && lc->cmdsize >= sizeof(struct dylib_command)) {
			const struct dylib_command *dc = (const struct dylib_command *)lc;
			uint32_t off = dc->dylib.name.offset;

			if (off >= sizeof(struct dylib_command) && off < lc->cmdsize) {
				const char *s = (const char *)lc + off;
				size_t max_len = (size_t)(lc->cmdsize - off);

				if (memchr(s, '\0', max_len) != NULL) {
					if (strstr(s, "QuartzCore") != NULL ||
					    strstr(s, "UIKit") != NULL ||
					    strstr(s, "SpringBoard") != NULL ||
					    strstr(s, "SplashBoard") != NULL ||
					    strstr(s, "CoverSheet") != NULL) {
						return true;
					}
				}
			}
			return false;
		}
		p += lc->cmdsize;
	}
	return false;
}

static void
hakios_on_image_added(const struct mach_header *header, intptr_t vmaddr_slide)
{
	(void)vmaddr_slide;
	if (atomic_load_explicit(&g_all_hooks_done, memory_order_acquire) != 0) {
		return;
	}
	if (!hakios_is_target_image(header)) {
		return;
	}
	atomic_store_explicit(&g_last_image_ns, hakios_mono_ns(), memory_order_relaxed);
	if (atomic_load_explicit(&g_image_wakeup, memory_order_acquire) != 0) {
		return;
	}
	pthread_mutex_lock(&g_wait_mutex);
	atomic_store_explicit(&g_image_wakeup, 1, memory_order_release);
	pthread_cond_signal(&g_wait_cond);
	pthread_mutex_unlock(&g_wait_mutex);
}

static _Atomic uint32_t g_mainq_alive = 0;

static void *
startup_stall_watch(void *argument)
{
	thread_t mthread = (thread_t)(uintptr_t)argument;

	/* a line every 10 s for 3 minutes, from this thread, whatever the main queue does: it says which sinks live */
	for (unsigned step = 1; step <= 36; step++) {
		sleep(10);
		if (atomic_load_explicit(&g_mainq_alive, memory_order_acquire) != 0) {
			say("hakios: hb %us main queue alive (fd 2 %s) hid=%u digi=%u send=%u touch=%u\n", step * 10,
		    fcntl(2, F_GETFD) < 0 ? "closed" : "open", atomic_load_explicit(&g_n_hid, memory_order_relaxed),
		    atomic_load_explicit(&g_n_digi, memory_order_relaxed), atomic_load_explicit(&g_n_send, memory_order_relaxed),
		    atomic_load_explicit(&g_n_touch, memory_order_relaxed));
			continue;
		}
		say("hakios: SpringBoard main queue still blocked at %us (fd 2 %s):\n", step * 10,
		    fcntl(2, F_GETFD) < 0 ? "closed" : "open");
		if (step <= 6) {
			stall_say(mthread, (uint64_t)step * 10000ULL);
		}
	}
	mach_port_deallocate(mach_task_self(), mthread);
	return NULL;
}

/*
 * One-shot runtime & dlopen setup, executed at most once via pthread_once OUTSIDE both
 * g_install_mutex and dyld's add_image callback lock.
 */
static void
hk_force_ui_invalidate_after_wake(void)
{
	id app = SEND(id, objc_getClass("UIApplication"), "sharedApplication");
	id windows = app != nil ? SEND(id, app, "windows") : nil;
	unsigned long count = windows != nil ? SEND(unsigned long, windows, "count") : 0;

	for (unsigned long i = 0; i < count; i++) {
		id w = ((id (*)(id, SEL, unsigned long))objc_msgSend)(windows, sel_registerName("objectAtIndex:"), i);
		if (w == nil) continue;
		id layer = RESPONDS(w, "layer") ? SEND(id, w, "layer") : nil;
		if (layer != nil) {
			if (RESPONDS(layer, "setNeedsDisplay")) SEND(void, layer, "setNeedsDisplay");
			if (RESPONDS(layer, "setNeedsLayout")) SEND(void, layer, "setNeedsLayout");
		}
		if (RESPONDS(w, "setNeedsLayout")) SEND(void, w, "setNeedsLayout");
	}
	Class ca_txn = objc_getClass("CATransaction");
	if (ca_txn != nil && class_respondsToSelector(object_getClass(ca_txn), sel_registerName("flush"))) {
		SEND(void, ca_txn, "flush");
	}
}

static void
hk_start_wake_commit_watch(void)
{
	static dispatch_source_t wake_timer;
	if (wake_timer != NULL) {
		return;
	}
	wake_timer = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0, dispatch_get_main_queue());
	if (wake_timer == NULL) {
		return;
	}
	dispatch_source_set_timer(wake_timer, dispatch_time(DISPATCH_TIME_NOW, 2 * NSEC_PER_SEC),
	    200 * NSEC_PER_MSEC, 50 * NSEC_PER_MSEC);
	dispatch_source_set_event_handler(wake_timer, ^{
		static int prev_blanked = 0;
		Class bl = objc_getClass("SBBacklightController");
		id shared = (bl != nil && class_respondsToSelector(object_getClass(bl), sel_registerName("sharedInstanceIfExists"))) ?
		    SEND(id, bl, "sharedInstanceIfExists") : nil;
		int blanked = 0;
		if (shared != nil && RESPONDS(shared, "screenIsOff")) {
			blanked = SEND(BOOL, shared, "screenIsOff") ? 1 : 0;
		} else if (shared != nil && RESPONDS(shared, "backlightState")) {
			long st = SEND(long, shared, "backlightState");
			blanked = (st == 0 || st == 3) ? 1 : 0;
		}
		if (prev_blanked && !blanked) {
			say("hakios: wake detected -> forcing full CoverSheet/SpringBoard CA commit\n");
			hk_force_ui_invalidate_after_wake();
			dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 120 * NSEC_PER_MSEC), dispatch_get_main_queue(), ^{
				hk_force_ui_invalidate_after_wake();
			});
			dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 350 * NSEC_PER_MSEC), dispatch_get_main_queue(), ^{
				hk_force_ui_invalidate_after_wake();
			});
		}
		prev_blanked = blanked;
	});
	dispatch_resume(wake_timer);
}

static const char *const kCCIconStatePath = "/private/var/mobile/Library/ControlCenter/ControlsIconState.plist";
static const char *const kCCDesiredStatePath = "/private/var/mobile/Library/ControlCenter/ControlsDesiredIconState.plist";
static const char *const kCCMigrationPath = "/private/var/mobile/Library/ControlCenter/ControlsMigrationSettings.plist";

/* Count total control icons across iconLists in ControlsIconState.plist (-1 if missing/unreadable, 0 if empty). */
static long
hk_count_cc_icons(const char *path)
{
	struct stat st;
	if (stat(path, &st) != 0 || st.st_size <= 0) {
		return -1;
	}
	Class dict_cls = objc_getClass("NSDictionary");
	Class str_cls = objc_getClass("NSString");
	if (dict_cls == NULL || str_cls == NULL) {
		return -1;
	}
	id path_str = SEND1(id, SEND(id, str_cls, "alloc"), "initWithUTF8String:", const char *, path);
	if (path_str == NULL) {
		return -1;
	}
	id dict = SEND1(id, SEND(id, dict_cls, "alloc"), "initWithContentsOfFile:", id, path_str);
	SEND(void, path_str, "release");
	if (dict == NULL) {
		return -1;
	}
	long total = 0;
	id key_lists = SEND1(id, SEND(id, str_cls, "alloc"), "initWithUTF8String:", const char *, "iconLists");
	if (key_lists != NULL) {
		id lists = SEND1(id, dict, "objectForKey:", id, key_lists);
		SEND(void, key_lists, "release");
		if (lists != NULL && RESPONDS(lists, "count") && RESPONDS(lists, "objectAtIndex:")) {
			unsigned long nlists = SEND(unsigned long, lists, "count");
			for (unsigned long i = 0; i < nlists; i++) {
				id page = SEND1(id, lists, "objectAtIndex:", unsigned long, i);
				if (page != NULL && RESPONDS(page, "count")) {
					total += (long)SEND(unsigned long, page, "count");
				}
			}
		}
	}
	SEND(void, dict, "release");
	return total;
}

/* ---- Sapphire hardware rear flashlight / torch bridge (kern.sweet_torch) ------------------------ */

static _Atomic long g_torch_level = 0;

static bool
hk_torch_supported(void)
{
	static int cached = -1;
	if (cached < 0) {
		int v = 0;
		size_t sz = sizeof(v);
		cached = (sysctlbyname("kern.sweet_torch", &v, &sz, NULL, 0) == 0) ? 1 : 0;
		if (cached) {
			atomic_store_explicit(&g_torch_level, (long)v, memory_order_relaxed);
		}
	}
	return cached != 0;
}

static void
hk_torch_apply_level(long level)
{
	if (level < 0) {
		level = 0;
	} else if (level > 4) {
		level = 4;
	}
	int req = (int)level;
	long prev = atomic_exchange_explicit(&g_torch_level, level, memory_order_acq_rel);
	if (hk_torch_supported()) {
		int r = sysctlbyname("kern.sweet_torch", NULL, NULL, &req, sizeof(req));
		if (level != prev || r != 0) {
			say("hakios: torch: level %ld -> %ld (sysctl rc=%d)\n", prev, level, r);
		}
	}
}

static BOOL
hk_return_yes(__unused id self, __unused SEL selector)
{
	return YES;
}

static float
hk_avflash_level(__unused id self, __unused SEL selector)
{
	long lvl = atomic_load_explicit(&g_torch_level, memory_order_relaxed);
	return (float)lvl / 4.0f;
}

static BOOL
hk_avflash_set_level(__unused id self, __unused SEL selector, float level, id *out_err)
{
	if (out_err != NULL) {
		*out_err = nil;
	}
	long lvl = 0;
	if (level > 0.01f) {
		lvl = (long)(level * 4.0f + 0.5f);
		if (lvl < 1) {
			lvl = 1;
		} else if (lvl > 4) {
			lvl = 4;
		}
	}
	hk_torch_apply_level(lvl);
	return YES;
}

static BOOL
hk_avflash_power_on(__unused id self, __unused SEL selector, id *out_err)
{
	if (out_err != NULL) {
		*out_err = nil;
	}
	long lvl = atomic_load_explicit(&g_torch_level, memory_order_relaxed);
	hk_torch_apply_level(lvl > 0 ? lvl : 4);
	return YES;
}

static void
hk_avflash_power_off(__unused id self, __unused SEL selector)
{
	hk_torch_apply_level(0);
}

static void (*orig_sb_flash_set_level)(id self, SEL sel, unsigned long level);
static void (*orig_sb_flash_on)(id self, SEL sel, id reason);
static void (*orig_sb_flash_off)(id self, SEL sel, id reason);

static void
hk_sb_flash_set_level(id self, SEL sel, unsigned long level)
{
	hk_torch_apply_level((long)level);
	if (orig_sb_flash_set_level != NULL) {
		orig_sb_flash_set_level(self, sel, level);
	}
}

static void
hk_sb_flash_on(id self, SEL sel, id reason)
{
	long lvl = atomic_load_explicit(&g_torch_level, memory_order_relaxed);
	hk_torch_apply_level(lvl > 0 ? lvl : 4);
	if (orig_sb_flash_on != NULL) {
		orig_sb_flash_on(self, sel, reason);
	}
}

static void
hk_sb_flash_off(id self, SEL sel, id reason)
{
	hk_torch_apply_level(0);
	if (orig_sb_flash_off != NULL) {
		orig_sb_flash_off(self, sel, reason);
	}
}

static void
hk_install_flashlight_hooks(const char *reason)
{
	static bool installed_av = false;
	static bool installed_sb = false;

	if (!hk_torch_supported()) {
		return;
	}
	if (!installed_av && objc_getClass("AVFlashlight") != NULL) {
		(void)replace_method_of_kind('+', "AVFlashlight", "hasFlashlight", 0, (IMP)hk_return_yes);
		(void)replace_method("AVFlashlight", "isAvailable", 0, (IMP)hk_return_yes);
		(void)replace_method("AVFlashlight", "isOverheated", 0, (IMP)hk_return_no);
		(void)replace_method("AVFlashlight", "flashlightLevel", 0, (IMP)hk_avflash_level);
		(void)replace_method("AVFlashlight", "setFlashlightLevel:withError:", 0, (IMP)hk_avflash_set_level);
		(void)replace_method("AVFlashlight", "turnPowerOnWithError:", 0, (IMP)hk_avflash_power_on);
		(void)replace_method("AVFlashlight", "turnPowerOff", 0, (IMP)hk_avflash_power_off);
		installed_av = true;
		say("hakios: torch (%s): hooked AVFlashlight -> kern.sweet_torch\n", reason);
	}
	if (!installed_sb && objc_getClass("SBUIFlashlightController") != NULL) {
		(void)replace_method("SBUIFlashlightController", "isAvailable", 0, (IMP)hk_return_yes);
		(void)replace_method("SBUIFlashlightController", "isOverheated", 0, (IMP)hk_return_no);
		orig_sb_flash_set_level = (void (*)(id, SEL, unsigned long))replace_method(
		    "SBUIFlashlightController", "setLevel:", 0, (IMP)hk_sb_flash_set_level);
		orig_sb_flash_on = (void (*)(id, SEL, id))replace_method(
		    "SBUIFlashlightController", "turnFlashlightOnForReason:", 0, (IMP)hk_sb_flash_on);
		orig_sb_flash_off = (void (*)(id, SEL, id))replace_method(
		    "SBUIFlashlightController", "turnFlashlightOffForReason:", 0, (IMP)hk_sb_flash_off);
		installed_sb = true;
		say("hakios: torch (%s): hooked SBUIFlashlightController -> kern.sweet_torch\n", reason);
	}
}

/* All 53 bundles under /System/Library/ControlCenter/Bundles/ declare UIRequiredDeviceCapabilities = ["arm64e"].
 * On ARMv8.0 Sapphire (no PAC hardware), MobileGestalt answers NO for "arm64e", causing CCSModuleRepository to
 * reject all 53 modules (loadable=0) and ControlCenterUI to render an empty grey screen with iconLists=[[]].
 * Strip "arm64e" (and "camera-flash" when kern.sweet_torch is active) from CCSModuleMetadata capability sets. */
static IMP orig_ccs_req_caps_for_info = NULL;
static IMP orig_ccs_req_caps = NULL;
static unsigned g_cc_arm64e_stripped = 0;

static id
hk_strip_arm64e_cap(id set)
{
	if (set == NULL || !RESPONDS(set, "containsObject:")) {
		return set;
	}
	Class nsstr_cls = objc_getClass("NSString");
	id arm64e = nsstr_cls != NULL ? SEND1(id, nsstr_cls, "stringWithUTF8String:", const char *, "arm64e") : NULL;
	id flash = (nsstr_cls != NULL && hk_torch_supported()) ?
	    SEND1(id, nsstr_cls, "stringWithUTF8String:", const char *, "camera-flash") : NULL;
	BOOL has_arm64e = arm64e != NULL && SEND1(BOOL, set, "containsObject:", id, arm64e);
	BOOL has_flash = flash != NULL && SEND1(BOOL, set, "containsObject:", id, flash);
	if (!has_arm64e && !has_flash) {
		return set;
	}
	id mut = RESPONDS(set, "mutableCopy") ? SEND(id, set, "mutableCopy") : NULL;
	if (mut == NULL) {
		return set;
	}
	if (has_arm64e) {
		SEND1(void, mut, "removeObject:", id, arm64e);
	}
	if (has_flash) {
		SEND1(void, mut, "removeObject:", id, flash);
	}
	id clean = RESPONDS(mut, "copy") ? SEND(id, mut, "copy") : NULL;
	SEND(void, mut, "release");
	if (clean != NULL) {
		SEND(id, clean, "autorelease");
	}
	if (++g_cc_arm64e_stripped == 1 || g_cc_arm64e_stripped == 53) {
		say("hakios: cc-fix: stripped arm64e/torch caps from CCSModuleMetadata (%u times so far)\n",
		    g_cc_arm64e_stripped);
	}
	return clean != NULL ? clean : set;
}

static id
hk_ccs_req_caps_for_info(id self, SEL sel, id info)
{
	id res = orig_ccs_req_caps_for_info != NULL
	    ? ((id (*)(id, SEL, id))orig_ccs_req_caps_for_info)(self, sel, info) : NULL;
	return hk_strip_arm64e_cap(res);
}

static id
hk_ccs_req_caps(id self, SEL sel)
{
	id res = orig_ccs_req_caps != NULL
	    ? ((id (*)(id, SEL))orig_ccs_req_caps)(self, sel) : NULL;
	return hk_strip_arm64e_cap(res);
}

static void
hk_install_cc_capability_hooks(const char *reason)
{
	if (orig_ccs_req_caps_for_info == NULL) {
		orig_ccs_req_caps_for_info = replace_method_of_kind('+', "CCSModuleMetadata",
		    "_requiredCapabilitiesForInfoDictionary:", 0, (IMP)hk_ccs_req_caps_for_info);
	}
	if (orig_ccs_req_caps == NULL) {
		orig_ccs_req_caps = replace_method_of_kind('-', "CCSModuleMetadata",
		    "requiredDeviceCapabilities", 0, (IMP)hk_ccs_req_caps);
	}
	say("hakios: cc-fix (%s): CCSModuleMetadata arm64e hooks installed (cls=%p, +info=%p, -caps=%p)\n",
	    reason, (void *)objc_getClass("CCSModuleMetadata"), (void *)orig_ccs_req_caps_for_info, (void *)orig_ccs_req_caps);
}

/* If ControlsIconState.plist was persisted empty (iconLists: [[]]) during an earlier broken boot, unlink it before
 * ControlCenterUI initializes so ControlsIconModelLoader regenerates the default iPadOS 26 tiles cleanly. */
static void
hk_reset_empty_control_center_early(void)
{
	long icons = hk_count_cc_icons(kCCIconStatePath);
	if (icons == 0) {
		int r1 = unlink(kCCIconStatePath);
		int r2 = unlink(kCCDesiredStatePath);
		int r3 = unlink(kCCMigrationPath);
		say("hakios: cc-fix: unlinked empty ControlsIconState.plist (0 icons) before ControlCenterUI init (unlink=%d,%d,%d)\n",
		    r1, r2, r3);
	} else {
		say("hakios: cc-fix: early ControlsIconState.plist check: icon_count=%ld\n", icons);
	}
}

static void
hk_verify_control_center(void)
{
	long icons = hk_count_cc_icons(kCCIconStatePath);
	say("hakios: cc-fix: post-boot ControlsIconState.plist icon_count=%ld\n", icons);
	/* Log CCSModuleRepository + CCUIModuleInstanceManager state so we see why ControlsIconModelLoader left iconLists empty */
	{
		Class repo_cls = objc_getClass("CCSModuleRepository");
		id repo = (repo_cls != NULL && class_getClassMethod(repo_cls, sel_registerName("repositoryWithDefaults"))) ?
		    SEND(id, repo_cls, "repositoryWithDefaults") :
		    ((repo_cls != NULL && class_getClassMethod(repo_cls, sel_registerName("sharedInstance"))) ?
		        SEND(id, repo_cls, "sharedInstance") : NULL);
		if (repo != NULL) {
			unsigned long loadable = RESPONDS(repo, "loadableModuleIdentifiers") ?
			    SEND(unsigned long, SEND(id, repo, "loadableModuleIdentifiers"), "count") : 9999;
			say("hakios: cc-fix: CCSModuleRepository=%p loadable=%lu\n", (void *)repo, loadable);
		} else {
			say("hakios: cc-fix: CCSModuleRepository cls=%p inst=nil\n", (void *)repo_cls);
		}
		Class mim_cls = objc_getClass("CCUIModuleInstanceManager");
		id mim = (mim_cls != NULL && class_getClassMethod(mim_cls, sel_registerName("sharedInstance"))) ?
		    SEND(id, mim_cls, "sharedInstance") : NULL;
		if (mim != NULL) {
			unsigned long mcnt = RESPONDS(mim, "moduleInstances") ?
			    SEND(unsigned long, SEND(id, mim, "moduleInstances"), "count") : 9999;
			say("hakios: cc-fix: CCUIModuleInstanceManager=%p instances=%lu\n", (void *)mim, mcnt);
		} else {
			say("hakios: cc-fix: CCUIModuleInstanceManager cls=%p inst=nil\n", (void *)mim_cls);
		}
	}
	if (icons > 0) {
		return;
	}
	Class sbcc_cls = objc_getClass("SBControlCenterController");
	if (sbcc_cls == NULL) {
		say("hakios: cc-fix: SBControlCenterController class not loaded\n");
		return;
	}
	id sbcc = NULL;
	if (class_getClassMethod(sbcc_cls, sel_registerName("sharedInstanceIfExists"))) {
		sbcc = SEND(id, sbcc_cls, "sharedInstanceIfExists");
	} else if (class_getClassMethod(sbcc_cls, sel_registerName("sharedInstance"))) {
		sbcc = SEND(id, sbcc_cls, "sharedInstance");
	} else {
		say("hakios: cc-fix: SBControlCenterController has neither sharedInstanceIfExists nor sharedInstance\n");
		return;
	}
	if (sbcc == NULL) {
		say("hakios: cc-fix: SBControlCenterController not yet instantiated\n");
		return;
	}
	id mvc = NULL;
	if (RESPONDS(sbcc, "viewController")) {
		mvc = SEND(id, sbcc, "viewController");
	} else if (RESPONDS(sbcc, "_controlCenterViewController")) {
		mvc = SEND(id, sbcc, "_controlCenterViewController");
	}
	if (mvc == NULL) {
		say("hakios: cc-fix: SBControlCenterController=%p has nil viewController\n", (void *)sbcc);
		return;
	}
	if (RESPONDS(mvc, "resetToDefaultLayout")) {
		say("hakios: cc-fix: invoking -[%s resetToDefaultLayout]\n", object_getClassName(mvc));
		SEND(void, mvc, "resetToDefaultLayout");
	} else if (RESPONDS(mvc, "resetToDefaultLayoutWithCompletionHandler:")) {
		say("hakios: cc-fix: invoking -[%s resetToDefaultLayoutWithCompletionHandler:nil]\n", object_getClassName(mvc));
		SEND1(void, mvc, "resetToDefaultLayoutWithCompletionHandler:", void *, NULL);
	} else {
		say("hakios: cc-fix: %s has no resetToDefaultLayout selector\n", object_getClassName(mvc));
		return;
	}
	dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 3 * NSEC_PER_SEC), dispatch_get_main_queue(), ^{
		say("hakios: cc-fix: after resetToDefaultLayout ControlsIconState.plist icon_count=%ld\n",
		    hk_count_cc_icons(kCCIconStatePath));
	});
}

static void
hakios_runtime_once_fn(void)
{
	int unlock_tok = 0, layers_tok = 0, switcher_tok = 0;

	/* Never perform synchronous UFS/SystemGroup directory walks on SpringBoard's main/ctor thread:
	 * run MCMeta seeding asynchronously on a low-priority background queue while toolsd also seeds it. */
	dispatch_async(dispatch_get_global_queue(DISPATCH_QUEUE_PRIORITY_LOW, 0), ^{
		seed_mc_migrated();
	});
	dispatch_async(dispatch_get_main_queue(), ^{
		accessibility_settings();
		load_tweaks();
		plain_vibrancy();
		ui_lite();
		hk_start_wake_commit_watch();
		dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 12 * NSEC_PER_SEC), dispatch_get_main_queue(), ^{
			hk_verify_control_center();
		});
	});
	wallpaper_cache();
	wallpaper_freeze();

	/*
	 * UIDevice won't call batteryLevel/batteryState unless monitoring is enabled. Flip it on once
	 * SpringBoard's run loop is running (the dispatch_after fires on the main queue, which means
	 * we are past UIApplication startup).
	 */
	dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 1 * NSEC_PER_SEC), dispatch_get_main_queue(), ^{
		Class uidev = objc_getClass("UIDevice");
		SEL current = sel_registerName("currentDevice");
		SEL monitoring = sel_registerName("setBatteryMonitoringEnabled:");
		id device = uidev ? ((id (*)(Class, SEL))objc_msgSend)(uidev, current) : nil;

		atomic_store_explicit(&g_mainq_alive, 1, memory_order_release);
		if (device && class_getInstanceMethod(object_getClass(device), monitoring)) {
			((void (*)(id, SEL, BOOL))objc_msgSend)(device, monitoring, YES);
		}
		watch_main_loop();
		{
			char arguments[1024] = "";
			size_t size = sizeof(arguments) - 1;

			if (sysctlbyname("kern.bootargs", arguments, &size, NULL, 0) == 0) {
				control_center_fades(arguments);
			}
		}
		say("hakios: battery: SOC=%d%% battery=%d charger=%d charging=%d\n",
		    sysctl_int("kern.hakios.battery_soc"), sysctl_int("kern.hakios.battery_present"),
		    sysctl_int("kern.hakios.battery_charger_present"), sysctl_int("kern.hakios.battery_charging"));
		battery_post_notifications();
	});

	dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 15 * NSEC_PER_SEC), dispatch_get_main_queue(), ^{
		hk_dismiss_coversheet_if_presented("15s");
		hk_windows_summary("15s");
	});
	dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 25 * NSEC_PER_SEC), dispatch_get_main_queue(), ^{
		unlock();
		hk_windows_summary("25s");
	});

	notify_register_dispatch("com.hakios.unlock", &unlock_tok, dispatch_get_main_queue(), ^(__unused int t) {
		unlock();
	});
	notify_register_dispatch("com.hakios.layers", &layers_tok, dispatch_get_main_queue(), ^(__unused int t) {
		layers();
	});
	notify_register_dispatch("com.hakios.switcher", &switcher_tok, dispatch_get_main_queue(), ^(__unused int t) {
		switcher();
	});
	if (hk_torch_supported()) {
		static int torch_toggle_tok = 0, torch_off_tok = 0;
		notify_register_dispatch("com.sapphire.torch.toggle", &torch_toggle_tok, dispatch_get_main_queue(), ^(__unused int t) {
			long cur = atomic_load_explicit(&g_torch_level, memory_order_relaxed);
			hk_torch_apply_level(cur > 0 ? 0 : 4);
		});
		notify_register_dispatch("com.sapphire.torch.off", &torch_off_tok, dispatch_get_main_queue(), ^(__unused int t) {
			hk_torch_apply_level(0);
		});
	}

	/*
	 * Belt-and-suspenders unlock. The user can always swipe up to open the home screen -- that
	 * works fine when the touch driver is doing its job. But if touch is still probing, has
	 * failed, or the panel is a FocalTech and the firmware upload is still chewing through
	 * ~114 KB of SPI (that takes a hot second during bring-up), the user ends up staring at a
	 * dark lock screen with nothing to swipe. So we just forcibly dismiss it after 10 seconds
	 * so Darwin always lands on the home screen even in the worst case. Harmless if touch is
	 * already working: the user just doesn't need to swipe themselves.
	 * With autounlock=0 among the kernel's arguments the lock screen stays until it is swiped away
	 * (to show the phone starting the way an iPhone does).
	 */
	{
		char args[1024] = "";
		size_t size = sizeof(args) - 1;
		const char *arg;

		if (sysctlbyname("kern.bootargs", args, &size, NULL, 0) == 0 && (arg = strstr(args, "autounlock=0")) != NULL &&
		    (arg == args || arg[-1] == ' ')) {
			say("hakios: the lock screen stays until it is swiped away (autounlock=0)\n");
			return;
		}
	}
	dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 10 * NSEC_PER_SEC), dispatch_get_main_queue(), ^{
		unlock();
	});
}

static bool
hakios_try_install_hooks(const char *reason, bool force_timeout)
{
	bool core_ready, all_groups, newly_completed = false;

	if (atomic_load_explicit(&g_all_hooks_done, memory_order_acquire) != 0) {
		return true;
	}

	pthread_mutex_lock(&g_install_mutex);

	if (!g_slide_ready) {
		size_t length = 0;
		const void *cache = _dyld_get_shared_cache_range(&length);

		if (cache != NULL && length > 0) {
			slide = (uintptr_t)cache - CACHE_BASE;
			g_slide_ready = true;
		}
	}

	if (!g_hooked_quartzcore &&
	    (force_timeout || (objc_getClass("CALayer") != NULL && objc_getClass("CADisplayLink") != NULL))) {
		display_link_rates();
		g_hooked_quartzcore = true;
	}

	if (!g_hooked_uikit &&
	    (force_timeout || (objc_getClass("UIDevice") != NULL && objc_getClass("UIApplication") != NULL))) {
		status_bar_fallback_is_split();
		original_app_send_event = (void (*)(id, SEL, id))replace_method("UIApplication", "sendEvent:", 0, (IMP)hk_app_send_event);
		original_gr_set_state = (void (*)(id, SEL, long))replace_method("UIGestureRecognizer", "setState:", 0, (IMP)hk_gr_set_state);
		original_handle_hid = (void (*)(id, SEL, void *))replace_method("UIApplication", "_handleHIDEvent:", 0, (IMP)hk_handle_hid_event);
		/*
		 * Battery hooks on UIDevice: these are the methods every app and SpringBoard itself calls, so
		 * hooking them here in the SpringBoard process covers both the status bar and any app that
		 * reads [UIDevice currentDevice].batteryLevel. The addresses are for Darwin userland 16.5 (20F66).
		 */
		original_battery_level = (float (*)(id, SEL))replace_method("UIDevice", "batteryLevel", 0x1897021b0UL, (IMP)battery_level);
		original_battery_state = (long (*)(id, SEL))replace_method("UIDevice", "batteryState", 0x189209794UL, (IMP)battery_state);
		original_battery_view_shows_percentage = (BOOL (*)(id, SEL))replace_method("_UIBatteryView", "showsPercentage",
		    0x189a9370cUL, (IMP)battery_view_shows_percentage);
		original_battery_view_set_shows_percentage = (void (*)(id, SEL, BOOL))replace_method("_UIBatteryView", "setShowsPercentage:",
		    0x18926e150UL, (IMP)battery_view_set_shows_percentage);
		original_battery_view_should_show_bolt = (BOOL (*)(id, SEL))replace_method("_UIBatteryView", "_shouldShowBolt",
		    0x189203e28UL, (IMP)battery_view_should_show_bolt);
		original_battery_view_charge_percent = (double (*)(id, SEL))replace_method("_UIBatteryView", "chargePercent",
		    0x189a935d8UL, (IMP)battery_view_charge_percent);
		original_battery_view_set_charge_percent = (void (*)(id, SEL, double))replace_method("_UIBatteryView", "setChargePercent:",
		    0x18928d310UL, (IMP)battery_view_set_charge_percent);
		/*
		 * Cellular, a survey first (the modem's bars come from the kernel: sysctl kern.hakios.cellular_*,
		 * drivers/modem/hakios.mpss.c): where UIKit makes the status bar's cellular entry from the raw data,
		 * and with which signature -- said in the log with the unslid address, for the hook to come.
		 */
		{
			static const char *const classes[] = { "_UIStatusBarDataCellularEntry", "_UIStatusBarData", "_UIStatusBarDataEntry" };
			const char *selector = "_cellularEntryWithData:signalStrengthEnabled:serviceEnabled:dataNetworkEnabled:serviceString:"
			    "serviceCrossfadeString:serviceBadgeString:serviceContentType:dataNetworkType:gsmSignalStrengthRaw:"
			    "gsmSignalStrengthBars:callForwardingType:lowDataModeActive:";

			for (unsigned c = 0; c < sizeof(classes) / sizeof(classes[0]); c++) {
				Class cls = objc_getClass(classes[c]);
				Method plus = cls ? class_getClassMethod(cls, sel_registerName(selector)) : NULL;
				Method minus = cls ? class_getInstanceMethod(cls, sel_registerName(selector)) : NULL;

				if (plus) {
					say("hakios: cellular: +[%s %s] at %#lx, types \"%s\"\n", classes[c], selector,
					    (uintptr_t)method_getImplementation(plus) - slide, method_getTypeEncoding(plus));
				}
				if (minus) {
					say("hakios: cellular: -[%s %s] at %#lx, types \"%s\"\n", classes[c], selector,
					    (uintptr_t)method_getImplementation(minus) - slide, method_getTypeEncoding(minus));
				}
				if (cls && !plus && !minus) {
					say("hakios: cellular: %s has no such method\n", classes[c]);
				}
			}
			say("hakios: cellular: the kernel says up=%d registered=%d bars=%d dbm=%d radio=%d\n", sysctl_int("kern.hakios.cellular_up"),
			    sysctl_int("kern.hakios.cellular_registered"), sysctl_int("kern.hakios.cellular_bars"),
			    sysctl_int("kern.hakios.cellular_dbm"), sysctl_int("kern.hakios.cellular_radio"));
		}
		signal_view_hook();
		say("hakios: battery UI (%s): level %s, state %s, shows%% %s, set-shows%% %s, bolt %s, chargePercent %s, setChargePercent %s\n",
		    reason,
		    original_battery_level ? "from QG" : "NOT replaced",
		    original_battery_state ? "from QG" : "NOT replaced",
		    original_battery_view_shows_percentage ? "ok" : "NO",
		    original_battery_view_set_shows_percentage ? "ok" : "NO",
		    original_battery_view_should_show_bolt ? "ok" : "NO",
		    original_battery_view_charge_percent ? "ok" : "NO",
		    original_battery_view_set_charge_percent ? "ok" : "NO");
		g_hooked_uikit = true;
	}

	if (!g_hooked_springboard &&
	    (force_timeout || objc_getClass("SBLockdownManager") != NULL || objc_getClass("SpringBoard") != NULL)) {
		IMP activation = replace_method("SBLockdownManager", "_setupActivationState", 0x1c4bc8dfcUL, (IMP)setup_activation_state);
		IMP poster_switcher, mc_setup, mc_cloud, mc_ci, mc_ci_if, ls_restr;

		original_set_setup_required_reason = (void (*)(id, SEL, long))replace_method("SBSetupManager",
		    "_setSetupRequiredReason:", 0x1c4cdd3a4UL, (IMP)set_setup_required_reason);
		original_lock_long_press = (void (*)(id, SEL, id))replace_method("SBLockHardwareButton", "longPress:", 0x1c4f6ab44UL,
		    (IMP)lock_long_press);
		poster_switcher = replace_method("SBMainDisplayPolicyAggregator", "_allowsCapabilityPosterSwitcherWithExplanation:",
		    0x1c507e0fcUL, (IMP)poster_switcher_allowed);
		original_switcher_wallpaper_overlay = (void (*)(id, SEL))replace_method("SBAppSwitcherPageView",
		    "_createOrDestroyWallpaperOverlayView", 0x1c4af7860UL, (IMP)switcher_wallpaper_overlay);
		poster_guard_install();
		posterboard_kill();
		mc_setup = replace_method("MCProfileConnection", "shouldShowSetupAssistant", 0, (IMP)hk_return_no);
		mc_cloud = replace_method("MCProfileConnection", "shouldShowCloudConfigurationUI", 0, (IMP)hk_return_no);
		mc_ci = replace_method("MCProfileConnection", "checkIn", 0, (IMP)hk_noop);
		mc_ci_if = replace_method("MCProfileConnection", "checkInIfNeeded", 0, (IMP)hk_noop);
		ls_restr = replace_method("_LSApplicationState", "isRestricted", 0, (IMP)hk_return_no);
		cellular_aggregator_hook();
		say("hakios: SpringBoard (%s): activation %s, setup assistant %s, MC(%s/%s/%s/%s) LS(%s), side button %s, poster switcher %s\n",
		    reason,
		    activation ? "answered here" : "NOT replaced",
		    original_set_setup_required_reason ? "refused" : "NOT replaced",
		    mc_setup ? "ok" : "no",
		    mc_cloud ? "ok" : "no",
		    mc_ci ? "ok" : "no",
		    mc_ci_if ? "ok" : "no",
		    ls_restr ? "ok" : "no",
		    original_lock_long_press ? "checked" : "NOT checked",
		    poster_switcher ? "not offered" : "NOT withheld");
		g_hooked_springboard = true;
	}

	if (!g_hooked_splashboard &&
	    (force_timeout || objc_getClass("XBApplicationSnapshotManifestImpl") != NULL || objc_getClass("XBApplicationSnapshot") != NULL)) {
		IMP snapshot_format = replace_method_of_kind('+', "XBApplicationSnapshotManifestImpl", "_outputFormatForSnapshot:",
		    0x1f1c91480UL, (IMP)snapshot_output_format);

		say("hakios: SpringBoard (%s): application snapshots %s\n",
		    reason, snapshot_format ? "as JPEG" : "NOT changed");
		g_hooked_splashboard = true;
	}

	if (!g_hooked_coversheet &&
	    (force_timeout || objc_getClass("CSBatteryChargingRingView") != NULL || objc_getClass("CSCoverSheetViewController") != NULL)) {
		original_ring_charging_level = (double (*)(id, SEL))replace_method("CSBatteryChargingRingView", "batteryChargingLevel",
		    0x1c48c2cf4UL, (IMP)ring_charging_level);
		say("hakios: battery UI (%s): lockscreen ring %s\n",
		    reason, original_ring_charging_level ? "ok" : "NO");
		g_hooked_coversheet = true;
	}

	{
		static bool g_hooked_cc_services = false;
		if (!g_hooked_cc_services && (force_timeout || objc_getClass("CCSModuleMetadata") != NULL)) {
			hk_install_cc_capability_hooks(reason);
			if (orig_ccs_req_caps_for_info != NULL || orig_ccs_req_caps != NULL || force_timeout) {
				g_hooked_cc_services = true;
			}
		}
		hk_install_flashlight_hooks(reason);
		all_groups = g_hooked_quartzcore && g_hooked_uikit && g_hooked_springboard &&
		    g_hooked_splashboard && g_hooked_coversheet && g_hooked_cc_services;
	}

	core_ready = (g_hooked_quartzcore && g_hooked_uikit && g_hooked_springboard) || force_timeout;

	pthread_mutex_unlock(&g_install_mutex);

	if (core_ready) {
		pthread_once(&g_runtime_once, hakios_runtime_once_fn);
	}
	if (all_groups && core_ready) {
		pthread_mutex_lock(&g_install_mutex);
		if (atomic_load_explicit(&g_all_hooks_done, memory_order_relaxed) == 0) {
			atomic_store_explicit(&g_all_hooks_done, 1, memory_order_release);
			newly_completed = true;
		}
		pthread_mutex_unlock(&g_install_mutex);
		if (newly_completed) {
			uint64_t now_ns = hakios_mono_ns();
			uint64_t elapsed_ms = now_ns >= g_init_start_ns ? (now_ns - g_init_start_ns) / 1000000ULL : 0;

			say("hakios: SpringBoard: all hooks installed (%s, %llu ms)\n",
			    reason, (unsigned long long)elapsed_ms);
		}
		return true;
	}
	return false;
}

static void *
hakios_poll_worker(void *arg)
{
	(void)arg;
	for (;;) {
		if (hakios_try_install_hooks("worker", false)) {
			break;
		}
		uint64_t now_ns = hakios_mono_ns();
		uint64_t elapsed_ns = now_ns >= g_init_start_ns ? (now_ns - g_init_start_ns) : 0;

		if (elapsed_ns >= HAKIOS_TIMEOUT_NS) {
			(void)hakios_try_install_hooks("timeout-60s", true);
			break;
		}
		uint64_t remaining_ns = HAKIOS_TIMEOUT_NS - elapsed_ns;
		uint64_t last_img_ns = atomic_load_explicit(&g_last_image_ns, memory_order_relaxed);
		bool recent_image = last_img_ns != 0 && now_ns >= last_img_ns &&
		    (now_ns - last_img_ns) < HAKIOS_IMAGE_BURST_NS;
		uint64_t step_ns = (elapsed_ns < HAKIOS_FAST_WINDOW_NS || recent_image) ?
		    HAKIOS_FAST_POLL_NS : HAKIOS_SLOW_POLL_NS;

		if (step_ns > remaining_ns) {
			step_ns = remaining_ns;
		}
		struct timespec rel = {
			.tv_sec = (time_t)(step_ns / 1000000000ULL),
			.tv_nsec = (long)(step_ns % 1000000000ULL),
		};
		bool woke_by_dyld = false;

		pthread_mutex_lock(&g_wait_mutex);
		if (atomic_load_explicit(&g_image_wakeup, memory_order_acquire) == 0 &&
		    atomic_load_explicit(&g_all_hooks_done, memory_order_acquire) == 0) {
			pthread_cond_timedwait_relative_np(&g_wait_cond, &g_wait_mutex, &rel);
		}
		woke_by_dyld = atomic_load_explicit(&g_image_wakeup, memory_order_acquire) != 0;
		atomic_store_explicit(&g_image_wakeup, 0, memory_order_release);
		pthread_mutex_unlock(&g_wait_mutex);

		if (woke_by_dyld && atomic_load_explicit(&g_all_hooks_done, memory_order_acquire) == 0) {
			/* Yield briefly so dyld releases its loader lock and libobjc finishes map_images. */
			usleep(1000);
		}
	}
	return NULL;
}

static void
hakios_springboard_init_once(void)
{
	const char *name = getprogname();
	int token = 0;

	if (name == NULL) {
		return;
	}
	if (strcmp(name, "SpringBoard") != 0) {
		static char who[64];

		snprintf(who, sizeof(who), " of %s", name);
		layers_of = who;
		if ((say_fd = open("/dev/console", O_WRONLY | O_NOCTTY)) < 0) {
			say_fd = 2;
		}
		say("hakios: in %s[%d]: its layers are said on the notification com.hakios.layers\n", name, getpid());
		notify_register_dispatch("com.hakios.layers", &token, dispatch_get_main_queue(), ^(__unused int t) {
			layers();
		});
		return;
	}
	say_fd = 2;
	caenv();
	hk_reset_empty_control_center_early();
	pthread_once(&g_tb_once, hakios_init_timebase_once);
	g_init_start_ns = hakios_mono_ns();
	if (pthread_main_np() != 0) {
		pthread_t sw;
		thread_t mt = mach_thread_self();

		main_stack_top = (uintptr_t)pthread_get_stackaddr_np(pthread_self());
		main_stack_bottom = main_stack_top - pthread_get_stacksize_np(pthread_self());
		if (pthread_create(&sw, NULL, startup_stall_watch, (void *)(uintptr_t)mt) == 0) {
			pthread_detach(sw);
		} else {
			mach_port_deallocate(mach_task_self(), mt);
		}
	}
	if (!hakios_try_install_hooks("ctor", false)) {
		pthread_t worker;

		_dyld_register_func_for_add_image(hakios_on_image_added);
		if (pthread_create(&worker, NULL, hakios_poll_worker, NULL) == 0) {
			pthread_detach(worker);
		} else {
			say("hakios: SpringBoard: pthread_create failed; scheduling main-queue fallback\n");
			dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 1 * NSEC_PER_SEC), dispatch_get_main_queue(), ^{
				(void)hakios_try_install_hooks("mainq-fallback", true);
			});
		}
	}
	{
		char args[1024] = "";
		size_t size = sizeof(args) - 1;
		const char *delay;

		if (sysctlbyname("kern.bootargs", args, &size, NULL, 0) == 0 && (delay = strstr(args, "sb_delay=")) != NULL &&
		    (delay == args || delay[-1] == ' ')) {
			usleep((useconds_t)(atof(delay + 9) * 1e6));
		}
	}
}

__attribute__((constructor))
static void
hakios_springboard_init(void)
{
	pthread_once(&g_ctor_once, hakios_springboard_init_once);
}
