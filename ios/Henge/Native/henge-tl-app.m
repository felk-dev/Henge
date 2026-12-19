/* Mac apps with windows (experimental): an AppKit app loaded by Henge's translation layer and run on the main thread
   against Henge's AppKit (tl/shim/appkit), its windows shown by MacScreenView (Swift) through the calls below. */
#import <CoreGraphics/CoreGraphics.h>
#import <CoreText/CoreText.h>
#import <Foundation/Foundation.h>
#import <QuartzCore/QuartzCore.h>
#import <objc/message.h>
#include <dlfcn.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <string.h>

#include "henge-ios-jit.h"
#include "henge-tl.h"
#include "henge-vm.h"
#include "../../../tl/loader/tl_loader.h"
#include "../../../tl/shim/appkit/HKShim.h"

HengeDualMapping *henge_ios_jit_get_mapping(void);
extern _Atomic int henge_tl_ran;
void henge_tl_mark_ran(void); /* henge-tl.c: one program or app per launch */

static TlImage *g_exe;
static NSString *g_app;
static NSArray<NSString *> *g_args;
static void (*g_changed)(void);
static void (*g_discard_marked)(void);
static HKPresenter g_presenter = {{1180, 680}, 3, NULL};

static void log_line(const char *line) { fprintf(stderr, "%s\n", line); }

/* Henge's AppKit for what iOS lacks; iOS's own libraries for the rest. A library iOS keeps elsewhere (AudioUnit's
   calls are in AudioToolbox) is found by name among what is loaded. */
static void *shim_lookup(const char *install_name, const char *symbol) {
    void *s = hk_lookup(install_name, symbol);
    if (s) return s;
    char buf[1024];
    if (install_name && *install_name && !tl_ios_map_install_name(install_name, buf, sizeof buf) && strncmp(symbol, "_OBJC_", 6))
        return dlsym(RTLD_DEFAULT, symbol + 1);
    return NULL;
}

/* iOS's library names. Built for the Mac (tests/test_tl_app), the frameworks whose Mac versions load the real
   AppKit are refused as well, as tl/tools/tlios does: on iOS they don't, and with AppKit loaded UIFoundation draws
   text the AppKit way, which iOS never does. */
static const char *map_name(const char *name, char *buf, size_t len) {
#if TARGET_OS_OSX
    static const char *const appkit_loaders[] = {"/AuthenticationServices.framework/", "/ScreenCaptureKit.framework/",
                                                 "/MediaPlayer.framework/", "/SafariServices.framework/",
                                                 "/LocalAuthenticationEmbeddedUI.framework/", "/Accessibility.framework/",
                                                 "/MetalKit.framework/", "/WebKit.framework/", "/AVKit.framework/", "/StoreKit.framework/", NULL};
    for (int i = 0; appkit_loaders[i]; i++)
        if (strstr(name, appkit_loaders[i])) return NULL;
#endif
    return tl_ios_map_install_name(name, buf, len);
}

/* A process the app starts inside Henge (processes as threads) runs as its own .app: a helper's bundle. */
static void process_started(int ns, const char *path) {
    const char *macos = strstr(path, ".app/Contents/MacOS/");
    if (!macos) return;
    char app[4096];
    snprintf(app, sizeof app, "%.*s", (int)(macos - path + 4), path);
    tl_adopt_ns_bundle(ns, app);
    fprintf(stderr, "henge: tl: process %d runs %s\n", ns, app);
}

/* Where each of the app's libraries went, for reading a crash's addresses later. */
static void image_linked(TlImage *im) {
    fprintf(stderr, "henge: tl: image %s at %p (%zu MB)\n", tl_image_path(im), tl_image_base(im), tl_image_size(im) >> 20);
}

static void window_changed(NSWindow *window, int visible) {
    (void)window, (void)visible;
    if (g_changed) g_changed();
}

/* Google Chrome itself (not Chromium): its pages need renderer processes. */
static BOOL is_branded_chrome(NSString *app) {
    NSString *fw = [app stringByAppendingPathComponent:@"Contents/Frameworks/Google Chrome Framework.framework"];
    return [[NSFileManager defaultManager] fileExistsAtPath:fw];
}

static BOOL is_electron_app(NSString *app) {
    NSString *fw = [app stringByAppendingPathComponent:@"Contents/Frameworks/Electron Framework.framework"];
    return [[NSFileManager defaultManager] fileExistsAtPath:fw];
}

/* Unix domain sockets (VS Code's 1.15-main.sock) have a 103-byte sun_path limit, which iOS's
   /var/mobile/Containers/Data/Application/<UUID>/Library/Application Support/Mac Apps/<Name> exceeds.
   Give Electron apps a short 2-hex symlink in tmp/ pointing to the persistent Application Support dir. */
static NSString *short_electron_data_dir(NSString *targetDir, NSString *appName) {
#if !TARGET_OS_OSX
    NSString *home = NSHomeDirectory();
    if ([home hasPrefix:@"/private/var/"]) home = [home substringFromIndex:8];
    NSString *tmp = [home stringByAppendingPathComponent:@"tmp"];
    NSFileManager *fm = [NSFileManager defaultManager];
    [fm createDirectoryAtPath:tmp withIntermediateDirectories:YES attributes:nil error:nil];
    uint32_t h = 2166136261u;
    for (const char *p = appName.UTF8String; p && *p; p++) h = (h ^ (uint8_t)*p) * 16777619u;
    for (uint32_t step = 0; step < 256; step++) {
        NSString *link = [tmp stringByAppendingPathComponent:[NSString stringWithFormat:@"%02x", (h + step) & 0xffu]];
        NSString *existing = [fm destinationOfSymbolicLinkAtPath:link error:nil];
        if (existing) {
            if ([existing isEqualToString:targetDir]) return link;
            continue;
        }
        if ([fm fileExistsAtPath:link]) continue;
        if ([fm createSymbolicLinkAtPath:link withDestinationPath:targetDir error:nil]) return link;
    }
#endif
    return targetDir;
}

/* What the app's main is given: for a browser built on Chromium (Chrome's open-source build, Electron and CEF apps
   alike) the switches that keep it in one process, without a JIT, drawing in software: what iOS allows. */
static NSArray<NSString *> *arguments_for(NSString *app, NSString *exe) {
    NSMutableArray *args = [NSMutableArray arrayWithObject:exe];
    NSString *fw = [app stringByAppendingPathComponent:@"Contents/Frameworks"];
    NSArray *names = [[NSFileManager defaultManager] contentsOfDirectoryAtPath:fw error:nil];
    BOOL chromium = NO, branded = NO, electron = NO;
    for (NSString *n in names) {
        /* Chromium-based browsers ship "<Name> Framework.framework" with Chromium's helper apps inside (Chrome,
           Chromium, Helium, Brave, Edge...); CEF and Electron apps carry their framework by name. */
        NSString *helpers = [fw stringByAppendingPathComponent:[n stringByAppendingPathComponent:@"Versions/Current/Helpers"]];
        if ([n isEqualToString:@"Chromium Embedded Framework.framework"] || [n isEqualToString:@"Electron Framework.framework"] ||
            ([n hasSuffix:@" Framework.framework"] && [[NSFileManager defaultManager] fileExistsAtPath:helpers]))
            chromium = YES;
        if ([n isEqualToString:@"Google Chrome Framework.framework"] || [n hasPrefix:@"Google Chrome for Testing"]) branded = YES;
        if ([n isEqualToString:@"Electron Framework.framework"]) electron = YES;
    }
    if (chromium) {
        NSString *appName = app.lastPathComponent.stringByDeletingPathExtension;
        NSString *data = [NSSearchPathForDirectoriesInDomains(NSApplicationSupportDirectory, NSUserDomainMask, YES).firstObject
            stringByAppendingPathComponent:[@"Mac Apps/" stringByAppendingString:appName]];
        [[NSFileManager defaultManager] createDirectoryAtPath:data withIntermediateDirectories:YES attributes:nil error:nil];
        NSString *userData = electron ? short_electron_data_dir(data, appName) : data;
        [args addObject:[@"--user-data-dir=" stringByAppendingString:userData]];
        if (electron && !getenv("HENGE_TL_ELECTRON_SINGLE"))
            /* Electron does not run as one process (its windows wait for a renderer that never comes): its helpers run
               as processes inside Henge, as few as it allows. */
            [args addObjectsFromArray:@[
                @"--in-process-gpu", @"--enable-features=NetworkServiceInProcess2", @"--renderer-process-limit=1",
                @"--disable-site-isolation-trials", @"--disable-features=RemoteCoreAnimationAPI,SpareRendererForSitePerProcess",
            ]];
        else if (branded)
            /* Google builds Chrome without its in-process renderer (content/browser/browser_main_loop.cc), so its
               renderers run as processes inside Henge, as few as Chrome allows: the GPU and network services in
               the browser, one renderer, no site isolation, no extensions, no WebUI toolbar or preloaded WebUI
               (each would be another renderer, another copy of Chrome's 250 MB of code). */
            [args addObjectsFromArray:@[
                @"--in-process-gpu", @"--enable-features=NetworkServiceInProcess2", @"--renderer-process-limit=1",
                @"--process-per-site", @"--disable-site-isolation-trials", @"--disable-extensions",
                @"--disable-component-extensions-with-background-pages", @"--disable-default-apps",
                @"--disable-features=RemoteCoreAnimationAPI,SpareRendererForSitePerProcess,PreloadTopChromeWebUI,"
                @"WebUIToolbar,WebUIReloadButton,WebUIBackForwardButton,WebUIHomeButton,WebUISplitTabsButton,"
                @"InitialWebUI,InitialWebUIWithoutExtensions",
            ]];
        else if (electron)
            /* Electron as one process (HENGE_TL_ELECTRON_SINGLE): its Node.js has already enabled V8's WebAssembly
               trap handler in this process, and the renderer's second enabling would be fatal. */
            [args addObjectsFromArray:@[@"--single-process", @"--disable-features=RemoteCoreAnimationAPI,WebAssemblyTrapHandler"]];
        else
            [args addObjectsFromArray:@[
                @"--single-process", @"--disable-extensions",
                @"--disable-component-extensions-with-background-pages", @"--disable-default-apps",
                @"--disable-features=RemoteCoreAnimationAPI,SpareRendererForSitePerProcess,PreloadTopChromeWebUI,"
                @"WebUIToolbar,WebUIReloadButton,WebUIBackForwardButton,WebUIHomeButton,WebUISplitTabsButton,"
                @"InitialWebUI,InitialWebUIWithoutExtensions",
            ]];
        [args addObjectsFromArray:@[
            @"--no-sandbox", @"--test-type", /* no "unsupported command-line flag" bar over the page */
            @"--js-flags=--jitless", @"--use-mock-keychain", @"--no-first-run",
            @"--no-default-browser-check", @"--disable-component-update", @"--disable-background-networking",
            @"--disable-gpu", @"--disable-gpu-compositing", @"--disable-software-rasterizer",
            /* Skip AVFoundation/DeckLink camera probing in VideoCaptureService: under --single-process
               InProcessUtilityThread has no CFRunLoop, so VideoCaptureDeviceFactoryApple aborts on
               EnsureRunsOnCFRunLoopEnabledThread(). */
            @"--video-capture-use-virtual-devices-only",
            @"--window-position=0,0",
            [NSString stringWithFormat:@"--window-size=%d,%d", (int)g_presenter.screen_size.width, (int)g_presenter.screen_size.height],
        ]];
    }
#if TARGET_OS_OSX
    if (getenv("HENGE_TL_EXTRA_ARGS")) /* the Mac test only: more switches, space-separated */
        for (NSString *a in [@(getenv("HENGE_TL_EXTRA_ARGS")) componentsSeparatedByString:@" "])
            if (a.length) [args addObject:a];
#endif
    return args;
}

void henge_tl_app_set_screen(double width, double height, double scale) {
    g_presenter.screen_size = CGSizeMake(width, height);
    g_presenter.scale = scale;
}

void henge_tl_app_on_change(void (*callback)(void)) { g_changed = callback; }
void henge_tl_app_on_discard_marked_text(void (*callback)(void)) { g_discard_marked = callback; }

static __weak id g_last_marked_client;
static NSString *g_last_marked_text;
static __weak id g_discarded_client;
static NSString *g_discarded_marked;

static void clear_ime_tracking(void) {
    g_last_marked_client = nil;
    g_last_marked_text = nil;
    g_discarded_client = nil;
    g_discarded_marked = nil;
}

static long range_loc_log(NSRange r) {
    return r.location == NSNotFound ? -1L : (long)r.location;
}

static void client_query_state(id client, BOOL *out_hm, NSRange *out_sel, NSRange *out_mrk) {
    if (out_hm) *out_hm = NO;
    if (out_sel) *out_sel = NSMakeRange(NSNotFound, 0);
    if (out_mrk) *out_mrk = NSMakeRange(NSNotFound, 0);
    if (!client) return;
    if (out_hm) {
        SEL hm = NSSelectorFromString(@"hasMarkedText");
        if ([client respondsToSelector:hm])
            *out_hm = ((BOOL (*)(id, SEL))objc_msgSend)(client, hm);
    }
    if (out_sel) {
        SEL sr = NSSelectorFromString(@"selectedRange");
        if ([client respondsToSelector:sr])
            *out_sel = ((NSRange (*)(id, SEL))objc_msgSend)(client, sr);
    }
    if (out_mrk) {
        SEL mr = NSSelectorFromString(@"markedRange");
        if ([client respondsToSelector:mr])
            *out_mrk = ((NSRange (*)(id, SEL))objc_msgSend)(client, mr);
    }
}

static void ime_diag(const char *fmt, ...) {
    static int count;
    if (count >= 160) return;
    count++;
    va_list ap;
    va_start(ap, fmt);
    fprintf(stderr, "henge: tl: ime: ");
    vfprintf(stderr, fmt, ap);
    fprintf(stderr, "\n");
    va_end(ap);
}

static id active_text_client(void);

static void on_discard_marked(void) {
    id client = active_text_client();
    BOOL hasMarked = NO;
    NSRange sel = NSMakeRange(NSNotFound, 0);
    NSRange mrk = NSMakeRange(NSNotFound, 0);
    client_query_state(client, &hasMarked, &sel, &mrk);
    BOOL sameClient = (client != nil && client == g_last_marked_client && g_last_marked_text.length > 0);
    unsigned long lastLen = (unsigned long)g_last_marked_text.length;
    if (sameClient) {
        g_discarded_client = client;
        g_discarded_marked = g_last_marked_text;
    } else {
        if (g_discard_marked) g_discard_marked();
        if (!client || client != g_last_marked_client)
            clear_ime_tracking();
    }
    ime_diag("discard cls=%s hm=%d sel=(%ld,%lu) mrk=(%ld,%lu) lastLen=%lu reset=%d",
             client ? object_getClassName(client) : "(nil)", hasMarked ? 1 : 0,
             range_loc_log(sel), (unsigned long)sel.length,
             range_loc_log(mrk), (unsigned long)mrk.length,
             lastLen, sameClient ? 0 : 1);
}

#if !TARGET_OS_OSX
static void keep_prewarmed_font(CFMutableArrayRef arr, CTFontRef f) {
    if (!f) return;
    CFCharacterSetRef cs = CTFontCopyCharacterSet(f);
    if (cs) CFRelease(cs);
    CGFontRef cg = CTFontCopyGraphicsFont(f, NULL);
    if (cg) CGFontRelease(cg);
    CFArrayAppendValue(arr, f);
    CFRelease(f);
}

static void prewarm_system_fonts(void) {
    static CFMutableArrayRef kept;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        kept = CFArrayCreateMutable(NULL, 0, &kCFTypeArrayCallBacks);
        static NSString *const names[] = {
            @"AppleSDGothicNeo-Regular",
            @"AppleSDGothicNeo-Medium",
            @"AppleSDGothicNeo-SemiBold",
            @"AppleSDGothicNeo-Bold",
            @"HelveticaNeue",
            @"AppleColorEmoji",
        };
        for (size_t i = 0; i < sizeof names / sizeof names[0]; i++)
            keep_prewarmed_font(kept, CTFontCreateWithName((__bridge CFStringRef)names[i], 13, NULL));

        NSString *samples = @"\uD55C\uAE00\u65E5\u672C\u8A9E\u4E2D\u6587\U0001F600";
        static const CFRange ranges[] = {{0, 2}, {2, 3}, {5, 2}, {7, 2}};
        static const CTFontUIFontType uiTypes[] = {kCTFontUIFontSystem, kCTFontUIFontEmphasizedSystem};
        for (size_t u = 0; u < 2; u++) {
            CTFontRef base = CTFontCreateUIFontForLanguage(uiTypes[u], 13, NULL);
            if (!base) continue;
            for (size_t r = 0; r < sizeof ranges / sizeof ranges[0]; r++) {
                CTFontRef sub = CTFontCreateForString(base, (__bridge CFStringRef)samples, ranges[r]);
                keep_prewarmed_font(kept, sub);
            }
            keep_prewarmed_font(kept, base);
        }
    });
}
#endif

int henge_tl_app_load(const char *app_path, char *err, size_t errlen) {
    @autoreleasepool {
        if (atomic_load(&henge_tl_ran)) return snprintf(err, errlen, "One Mac app per launch: quit Henge (swipe it away) and open it again."), -1;
        int vm = henge_vm_state();
        if (vm == 1 || vm == 3 || vm == 4) return snprintf(err, errlen, "Stop the Mac first: a Mac app and a Mac cannot run at once."), -1;
        HengeDualMapping *jit = henge_ios_jit_get_mapping();
        if (!jit || !jit->rw_addr || !jit->rx_addr) return snprintf(err, errlen, "Turn on JIT first."), -1;
        if (jit->size < (size_t)400 << 20) return snprintf(err, errlen, "The JIT region is too small (Settings > Performance > Code cache: 1 GB or more)."), -1;
        /* Google Chrome runs a renderer and a storage helper beside the browser, each with its own copy of Chrome's
           code (about 250 MB): four copies need the largest code cache. */
        if (is_branded_chrome(@(app_path)) && jit->size < (size_t)1400 << 20)
            return snprintf(err, errlen, "Google Chrome needs the largest code cache (Settings > Performance > Code cache: 1.5 GB). Chromium runs in less."), -1;
        HengeTlInfo info;
        if (henge_tl_info(app_path, &info, err, errlen)) return -1;
        static TlHost host;
        memset(&host, 0, sizeof host);
        size_t keep = (size_t)16 << 20; /* the region's start stays QEMU's way of finding it; the rest is the app's */
        tl_host_init_region(&host, jit->rx_addr + keep, jit->rw_addr + keep, jit->size - keep);
        host.map_install_name = map_name;
        host.shim_lookup = shim_lookup;
        host.log = log_line;
        host.soft_missing = 1;
        host.no_processes = 1; /* iOS starts no processes: the app's own programs run inside Henge (below) */
        host.processes_as_threads = 1;
        host.process_started = process_started;
        host.image_linked = image_linked;
        host.high_rooms = henge_ios_take_high_room(host.high_room, host.high_room_bytes); /* Chromium's large reservations */
        g_presenter.window_changed = window_changed;
        hk_set_presenter(&g_presenter);
        hk_on_discard_marked_text(on_discard_marked);
#if !TARGET_OS_OSX
        /* AppKit's font methods onto UIKit's font class (only those it lacks), now that a Mac app runs. Not on a Mac:
           there CoreText fonts are plain CF objects, and macOS's UIFoundation would take them for AppKit's. */
        hk_font_adopt(nil);
        prewarm_system_fonts();
        hk_surfaces_as_images(); /* a compositor's IOSurface frames, shown */
        hk_layer_autoresizing(); /* and layers sized by their autoresizing masks, as on a Mac */
#else
        if (getenv("HK_SURFACE_COPY")) hk_surfaces_as_images(); /* the Mac test of the iOS way */
#endif
        atomic_store(&henge_tl_ran, 1);
        henge_tl_mark_ran();
        fprintf(stderr, "henge: tl: loading the app %s\n", info.executable);
        g_exe = tl_load(&host, info.executable, err, errlen);
        if (!g_exe) return -1;
        g_app = @(app_path);
#if TARGET_OS_OSX
        tl_main_bundle_for_everyone(); /* the Mac test only: see tl_loader.h */
#endif
        /* The app's code sees its bundle as the main bundle; Henge keeps its own (tl_bundle.m). */
        if (tl_adopt_main_bundle(app_path)) fprintf(stderr, "henge: tl: %s has no bundle identifier\n", app_path);
        g_args = arguments_for(g_app, @(info.executable));
        if ([g_args containsObject:@"--single-process"] && !is_electron_app(g_app)) {
            size_t keep_host = (host.used + ((size_t)192 << 20) + 0x3FFFull) & ~(size_t)0x3FFFull;
            if (keep_host < host.size) {
                host.size = keep_host;
                henge_ios_jit_trim_tail(keep + keep_host);
            }
        }
        fprintf(stderr, "henge: tl: loaded %zu MB at %p\n", tl_image_size(g_exe) >> 20, tl_image_base(g_exe));
        return 0;
    }
}

/* HENGE_TL_DUMP=1 (henge-env.txt on the phone): each shown window's layer tree, logged 15 and 40 s after the app starts,
   with where it hangs in Henge's screen: for seeing why something the app draws does not show. */
static const char *bg_text(CGColorRef c) {
    static char buf[96];
    if (!c) return "";
    const CGFloat *k = CGColorGetComponents(c);
    size_t n = CGColorGetNumberOfComponents(c);
    if (n >= 4) snprintf(buf, sizeof buf, " bg(%.2f,%.2f,%.2f a=%.2f)", k[0], k[1], k[2], k[3]);
    else if (n == 2) snprintf(buf, sizeof buf, " bg(gray %.2f a=%.2f)", k[0], k[1]);
    else snprintf(buf, sizeof buf, " bg(%zu comps)", n);
    return buf;
}

static void dump_layer(CALayer *l, int depth) {
    if (depth > 14) return;
    CGRect f = l.frame;
    id c = l.contents;
    const char *kind = !c ? "" : CFGetTypeID((__bridge CFTypeRef)c) == CGImageGetTypeID() ? " image" : " contents:other";
    if (c && CFGetTypeID((__bridge CFTypeRef)c) == CGImageGetTypeID())
        fprintf(stderr, "%*s%s {%.0f,%.0f,%.0f,%.0f}%s %zux%zu scale=%.1f grav=%s%s%s%s op=%.2f%s\n", depth * 2, "", object_getClassName(l),
                f.origin.x, f.origin.y, f.size.width, f.size.height, kind, CGImageGetWidth((__bridge CGImageRef)c),
                CGImageGetHeight((__bridge CGImageRef)c), l.contentsScale, l.contentsGravity.UTF8String, l.hidden ? " HIDDEN" : "",
                l.geometryFlipped ? " flipped" : "", l.masksToBounds ? " clip" : "", l.opacity,
                CATransform3DIsIdentity(l.transform) ? "" : " transform");
    else
        fprintf(stderr, "%*s%s {%.0f,%.0f,%.0f,%.0f}%s%s%s%s%s op=%.2f%s sub=%lu\n", depth * 2, "", object_getClassName(l), f.origin.x,
                f.origin.y, f.size.width, f.size.height, kind, bg_text(l.backgroundColor), l.hidden ? " HIDDEN" : "",
                l.geometryFlipped ? " flipped" : "", l.masksToBounds ? " clip" : "", l.opacity,
                CATransform3DIsIdentity(l.transform) ? "" : " transform", (unsigned long)l.sublayers.count);
    for (CALayer *sub in l.sublayers) dump_layer(sub, depth + 1);
}

static void dump_windows(void) {
    NSArray<NSWindow *> *ws = hk_visible_windows();
    fprintf(stderr, "henge: tl: dump: %lu windows\n", (unsigned long)ws.count);
    for (NSWindow *w in ws) {
        CALayer *root = [w hk_rootLayer];
        fprintf(stderr, "henge: tl: dump: window %s frame {%.0f,%.0f,%.0f,%.0f}; hangs in:", object_getClassName(w), w.frame.origin.x,
                w.frame.origin.y, w.frame.size.width, w.frame.size.height);
        for (CALayer *up = root.superlayer; up; up = up.superlayer)
            fprintf(stderr, " %s{%.0f,%.0f,%.0f,%.0f}%s", object_getClassName(up), up.frame.origin.x, up.frame.origin.y, up.frame.size.width,
                    up.frame.size.height, up.geometryFlipped ? "F" : "");
        fprintf(stderr, "\n");
        dump_layer(root, 1);
    }
}

int henge_tl_app_run(void) {
    if (!g_exe) return -1;
    int argc = (int)g_args.count;
    const char **argv = calloc((size_t)argc + 1, sizeof *argv);
    for (int i = 0; i < argc; i++) argv[i] = strdup(g_args[i].UTF8String);
    const char *envp[] = {NULL};
    if (getenv("HENGE_TL_DUMP"))
        for (int i = 0; i < 2; i++) {
            CFRunLoopTimerRef d = CFRunLoopTimerCreateWithHandler(NULL, CFAbsoluteTimeGetCurrent() + (i ? 40 : 15), 0, 0, 0,
                                                                  ^(CFRunLoopTimerRef timer) { dump_windows(); });
            CFRunLoopAddTimer(CFRunLoopGetMain(), d, kCFRunLoopCommonModes);
            CFRelease(d);
        }
    char *orig_home = NULL;
#if !TARGET_OS_OSX
    NSString *docs = NSSearchPathForDirectoriesInDomains(NSDocumentDirectory, NSUserDomainMask, YES).firstObject;
    if (docs.length) {
        const char *cur_home = getenv("HOME");
        if (cur_home) orig_home = strdup(cur_home);
        NSString *macHome = [docs stringByAppendingPathComponent:@"Mac Apps/.home"];
        NSFileManager *fm = [NSFileManager defaultManager];
        for (NSString *sub in @[@"", @"Documents", @"Desktop", @"Downloads", @"Library/Application Support", @"Library/Caches"])
            [fm createDirectoryAtPath:[macHome stringByAppendingPathComponent:sub]
                withIntermediateDirectories:YES attributes:nil error:nil];
        setenv("HOME", macHome.UTF8String, 1);
        fprintf(stderr, "henge: tl: HOME=%s\n", macHome.UTF8String);
    }
#endif
    fprintf(stderr, "henge: tl: running the app's main on the main thread\n");
    int rc = tl_run_main(g_exe, argc, argv, envp);
    if (orig_home) {
        setenv("HOME", orig_home, 1);
        free(orig_home);
    }
    fprintf(stderr, "henge: tl: the app's main returned %d\n", rc);
    return rc;
}

/* Enters the app's main from a run-loop timer on the main thread, not from a main-queue block: the app's run loop
   then owns the main thread, and a block would keep every later main-queue block (SwiftUI's, Swift concurrency's
   main actor) waiting until the app quits. */
void henge_tl_app_run_soon(void (*finished)(int)) {
    CFRunLoopTimerRef t = CFRunLoopTimerCreateWithHandler(NULL, CFAbsoluteTimeGetCurrent() + 0.05, 0, 0, 0, ^(CFRunLoopTimerRef timer) {
        (void)timer;
        int rc = henge_tl_app_run();
        if (finished) finished(rc);
    });
    CFRunLoopAddTimer(CFRunLoopGetMain(), t, kCFRunLoopCommonModes);
    CFRelease(t);
}

/* ---- windows, for MacScreenView ---- */

static NSArray<NSWindow *> *shown(void) { return hk_visible_windows(); }

int henge_tl_app_window_count(void) { return (int)shown().count; }

void *henge_tl_app_window_layer(int index) {
    NSArray *ws = shown();
    return index >= 0 && index < (int)ws.count ? (__bridge void *)[ws[index] hk_rootLayer] : NULL;
}

int henge_tl_app_window_frame(int index, double *x, double *y, double *w, double *h) {
    NSArray<NSWindow *> *ws = shown();
    if (index < 0 || index >= (int)ws.count) return -1;
    NSRect f = ws[index].frame;
    *x = f.origin.x, *y = f.origin.y, *w = f.size.width, *h = f.size.height;
    return 0;
}

double henge_tl_app_screen_height(void) { return g_presenter.screen_size.height; }

static BOOL is_top_window(NSWindow *w) {
    return w.isVisible && !w.parentWindow && w.level == 0 && (w.styleMask & NSWindowStyleMaskTitled) != 0;
}

static NSArray<NSWindow *> *top_windows_sorted(NSWindow **out_key) {
    NSMutableArray<NSWindow *> *top = [NSMutableArray array];
    NSWindow *last = nil;
    for (NSWindow *w in shown()) {
        if (!is_top_window(w)) continue;
        [top addObject:w];
        last = w;
    }
    NSWindow *key = NSApp.keyWindow;
    if (!key || !is_top_window(key)) key = last;
    if (out_key) *out_key = key;
    [top sortUsingComparator:^NSComparisonResult(NSWindow *a, NSWindow *b) {
        return a.windowNumber < b.windowNumber ? NSOrderedAscending
             : a.windowNumber > b.windowNumber ? NSOrderedDescending : NSOrderedSame;
    }];
    return top;
}

const void *henge_tl_app_top_windows(void) {
    @autoreleasepool {
        NSWindow *key = nil;
        NSArray<NSWindow *> *ws = top_windows_sorted(&key);
        NSMutableArray *out = [NSMutableArray arrayWithCapacity:ws.count];
        for (NSWindow *w in ws) {
            [out addObject:@{
                @"number" : @(w.windowNumber),
                @"title" : w.title ?: @"",
                @"key" : @(w == key),
                @"closable" : @((w.styleMask & NSWindowStyleMaskClosable) != 0),
            }];
        }
        return (__bridge_retained const void *)out;
    }
}

static void log_window_action(const char *op, long target_num, NSWindow *w) {
    char order[128] = "";
    size_t pos = 0;
    for (NSWindow *sw in shown()) {
        if (!is_top_window(sw)) continue;
        int n = snprintf(order + pos, sizeof order - pos, "%s%ld", pos ? "," : "", (long)sw.windowNumber);
        if (n <= 0 || (size_t)n >= sizeof order - pos) break;
        pos += (size_t)n;
    }
    NSWindow *kw = NSApp.keyWindow;
    fprintf(stderr, "henge: tl: win %s target=%ld cls=%s key=%ld order=[%s]\n",
            op, target_num, w ? object_getClassName(w) : "(nil)",
            kw ? (long)kw.windowNumber : -1L, order);
}

void henge_tl_app_focus_window(long window_number) {
    CFRunLoopPerformBlock(CFRunLoopGetMain(), kCFRunLoopCommonModes, ^{
        NSWindow *w = [NSApp windowWithWindowNumber:(NSInteger)window_number];
        if (w && w.isVisible) [w makeKeyAndOrderFront:nil];
        log_window_action("focus", window_number, w);
    });
    CFRunLoopWakeUp(CFRunLoopGetMain());
}

void henge_tl_app_close_window(long window_number) {
    CFRunLoopPerformBlock(CFRunLoopGetMain(), kCFRunLoopCommonModes, ^{
        NSWindow *w = [NSApp windowWithWindowNumber:(NSInteger)window_number];
        if (w) [w performClose:nil];
        log_window_action("close", window_number, w);
    });
    CFRunLoopWakeUp(CFRunLoopGetMain());
}

/* A point on the screen (points, origin bottom left) to the frontmost window under it and a point in it. */
static NSWindow *window_at(double sx, double sy, CGPoint *local) {
    for (NSWindow *w in [shown() reverseObjectEnumerator]) {
        NSRect f = w.frame;
        if (sx >= f.origin.x && sx < NSMaxX(f) && sy >= f.origin.y && sy < NSMaxY(f)) {
            *local = CGPointMake(sx - f.origin.x, sy - f.origin.y);
            return w;
        }
    }
    return nil;
}

static __weak NSWindow *g_grab; /* the window a drag started in keeps it */

void henge_tl_app_mouse(int type, double sx, double sy, int clicks, unsigned long flags) {
    CGPoint local = CGPointZero;
    NSWindow *w = nil;
    if (g_grab && (type == NSEventTypeLeftMouseDragged || type == NSEventTypeLeftMouseUp)) {
        w = g_grab;
        local = CGPointMake(sx - w.frame.origin.x, sy - w.frame.origin.y);
    } else {
        w = window_at(sx, sy, &local);
    }
    if (getenv("HK_LOG_EVENTS") && type != NSEventTypeMouseMoved && type != NSEventTypeLeftMouseDragged)
        fprintf(stderr, "henge: tl: mouse %d at %.0f,%.0f (%d clicks): %s\n", type, sx, sy, clicks, w ? "a window" : "no window there");
    if (!w) return;
    if (type == NSEventTypeLeftMouseDown) g_grab = w;
    if (type == NSEventTypeLeftMouseUp) g_grab = nil;
    hk_post_mouse(w, (NSEventType)type, local, flags, clicks);
}

void henge_tl_app_scroll(double sx, double sy, double dx, double dy, int phase) {
    CGPoint local;
    NSWindow *w = window_at(sx, sy, &local);
    if (w) hk_post_scroll(w, local, dx, dy, (NSEventPhase)phase);
}

void henge_tl_app_key(int down, unsigned short keycode, const char *chars, unsigned long flags) {
    NSWindow *w = NSApp.keyWindow ?: shown().lastObject;
    if (!w) return;
    NSString *c = chars ? @(chars) : @"";
    hk_post_key(w, down ? NSEventTypeKeyDown : NSEventTypeKeyUp, keycode, c, c, flags);
}

static id active_text_client(void) {
    NSWindow *w = NSApp.keyWindow ?: shown().lastObject;
    id r = w.firstResponder;
    SEL ins = NSSelectorFromString(@"insertText:replacementRange:");
    SEL mrk = NSSelectorFromString(@"setMarkedText:selectedRange:replacementRange:");
    if (r && ([r respondsToSelector:ins] || [r respondsToSelector:mrk])) return r;
    NSTextInputContext *ctx = [NSTextInputContext currentInputContext];
    return ctx.client;
}

static void log_ime_client_once(id client) {
    static int logged;
    if (!logged) {
        logged = 1;
        fprintf(stderr, "henge: tl: ime client=%s\n", client ? object_getClassName(client) : "(nil)");
    }
}

static BOOL client_committed_prev_range(id client, NSString *prev, NSRange *out_range) {
    if (!client || !prev.length) return NO;
    SEL hm = NSSelectorFromString(@"hasMarkedText");
    if (![client respondsToSelector:hm]) return NO;
    if (((BOOL (*)(id, SEL))objc_msgSend)(client, hm)) return NO;
    SEL selRange = NSSelectorFromString(@"selectedRange");
    SEL subSel = NSSelectorFromString(@"attributedSubstringForProposedRange:actualRange:");
    if (![client respondsToSelector:selRange] || ![client respondsToSelector:subSel]) return NO;
    NSRange sel = ((NSRange (*)(id, SEL))objc_msgSend)(client, selRange);
    if (sel.location == NSNotFound || sel.location < prev.length) return NO;
    NSRange req = NSMakeRange(sel.location - prev.length, prev.length);
    NSRange actual = NSMakeRange(NSNotFound, 0);
    id sub = ((id (*)(id, SEL, NSRange, NSRange *))objc_msgSend)(client, subSel, req, &actual);
    NSString *subStr = [sub isKindOfClass:[NSAttributedString class]] ? [(NSAttributedString *)sub string]
                     : [sub isKindOfClass:[NSString class]] ? (NSString *)sub : nil;
    if (!subStr || ![subStr isEqualToString:prev]) return NO;
    if (out_range) {
        NSUInteger selLen = sel.length == NSNotFound ? 0 : sel.length;
        *out_range = NSMakeRange(req.location, prev.length + selLen);
    }
    return YES;
}

static NSString *match_committed_prev(id client, NSString *prev, NSRange *out_stale) {
    if (prev.length && client_committed_prev_range(client, prev, out_stale))
        return prev;
    NSString *disc = (client && client == g_discarded_client) ? g_discarded_marked : nil;
    if (disc.length && (!prev || ![disc isEqualToString:prev]) &&
        client_committed_prev_range(client, disc, out_stale))
        return disc;
    NSString *last = (client && client == g_last_marked_client) ? g_last_marked_text : nil;
    if (last.length && (!prev || ![last isEqualToString:prev]) && (!disc || ![last isEqualToString:disc]) &&
        client_committed_prev_range(client, last, out_stale))
        return last;
    return nil;
}

void henge_tl_app_insert_text(const char *utf8, const char *prev_marked) {
    if (!utf8 || !*utf8) return;
    NSString *s = [NSString stringWithUTF8String:utf8];
    if (!s.length) return;
    id client = active_text_client();
    log_ime_client_once(client);
    SEL sel = NSSelectorFromString(@"insertText:replacementRange:");
    if (client && [client respondsToSelector:sel]) {
        BOOL hm0 = NO, hm1 = NO;
        NSRange sel0 = NSMakeRange(NSNotFound, 0), mrk0 = NSMakeRange(NSNotFound, 0);
        NSRange sel1 = NSMakeRange(NSNotFound, 0), mrk1 = NSMakeRange(NSNotFound, 0);
        client_query_state(client, &hm0, &sel0, &mrk0);
        NSRange repl = NSMakeRange(NSNotFound, 0);
        NSString *prev = (prev_marked && *prev_marked) ? [NSString stringWithUTF8String:prev_marked] : nil;
        unsigned long pLen = (unsigned long)prev.length;
        unsigned long dLen = (unsigned long)((client == g_discarded_client) ? g_discarded_marked.length : 0);
        NSRange stale = NSMakeRange(NSNotFound, 0);
        NSString *matched = match_committed_prev(client, prev, &stale);
        const char *act = "direct";
        if (matched) {
            if ([s isEqualToString:matched]) {
                if (stale.length == matched.length) {
                    clear_ime_tracking();
                    ime_diag("ins cls=%s hm=%d sel=(%ld,%lu) mrk=(%ld,%lu) sLen=%lu pLen=%lu dLen=%lu act=skip-dup",
                             object_getClassName(client), hm0 ? 1 : 0,
                             range_loc_log(sel0), (unsigned long)sel0.length,
                             range_loc_log(mrk0), (unsigned long)mrk0.length,
                             (unsigned long)s.length, pLen, dLen);
                    return;
                }
                repl = stale;
                act = "replace-eq-sel";
            } else if ([s hasPrefix:matched] && stale.length == matched.length) {
                s = [s substringFromIndex:matched.length];
                act = "strip-prefix";
                if (!s.length) {
                    clear_ime_tracking();
                    ime_diag("ins cls=%s hm=%d sel=(%ld,%lu) mrk=(%ld,%lu) sLen=0 pLen=%lu dLen=%lu act=strip-prefix",
                             object_getClassName(client), hm0 ? 1 : 0,
                             range_loc_log(sel0), (unsigned long)sel0.length,
                             range_loc_log(mrk0), (unsigned long)mrk0.length,
                             pLen, dLen);
                    return;
                }
            } else {
                repl = stale;
                act = "replace-stale";
            }
        }
        ((void (*)(id, SEL, id, NSRange))objc_msgSend)(client, sel, s, repl);
        clear_ime_tracking();
        client_query_state(client, &hm1, &sel1, &mrk1);
        ime_diag("ins cls=%s hm=%d->%d sel=(%ld,%lu)->(%ld,%lu) mrk=(%ld,%lu) sLen=%lu pLen=%lu dLen=%lu act=%s repl=(%ld,%lu)",
                 object_getClassName(client), hm0 ? 1 : 0, hm1 ? 1 : 0,
                 range_loc_log(sel0), (unsigned long)sel0.length,
                 range_loc_log(sel1), (unsigned long)sel1.length,
                 range_loc_log(mrk1), (unsigned long)mrk1.length,
                 (unsigned long)s.length, pLen, dLen, act,
                 range_loc_log(repl), (unsigned long)repl.length);
        return;
    }
    henge_tl_app_key(1, 0, utf8, 0);
    henge_tl_app_key(0, 0, utf8, 0);
}

void henge_tl_app_set_marked_text(const char *utf8, int sel_loc, int sel_len, const char *prev_marked) {
    id client = active_text_client();
    log_ime_client_once(client);
    SEL sel = NSSelectorFromString(@"setMarkedText:selectedRange:replacementRange:");
    if (!client || ![client respondsToSelector:sel]) return;
    NSString *s = utf8 ? [NSString stringWithUTF8String:utf8] : @"";
    if (!s) s = @"";
    BOOL hm0 = NO, hm1 = NO;
    NSRange sel0 = NSMakeRange(NSNotFound, 0), sel1 = NSMakeRange(NSNotFound, 0);
    client_query_state(client, &hm0, &sel0, NULL);
    NSRange repl = NSMakeRange(NSNotFound, 0);
    NSString *prev = (prev_marked && *prev_marked) ? [NSString stringWithUTF8String:prev_marked] : nil;
    unsigned long pLen = (unsigned long)prev.length;
    unsigned long dLen = (unsigned long)((client == g_discarded_client) ? g_discarded_marked.length : 0);
    NSRange stale = NSMakeRange(NSNotFound, 0);
    const char *act = "direct";
    if (match_committed_prev(client, prev, &stale)) {
        repl = stale;
        act = "replace-stale";
    }
    NSInteger len_total = (NSInteger)s.length;
    NSInteger loc = sel_loc < 0 ? len_total : (sel_loc > len_total ? len_total : sel_loc);
    NSInteger len = sel_len < 0 ? 0 : (loc + sel_len > len_total ? len_total - loc : sel_len);
    ((void (*)(id, SEL, id, NSRange, NSRange))objc_msgSend)(
        client, sel, s, NSMakeRange((NSUInteger)loc, (NSUInteger)len), repl);
    if (s.length > 0) {
        g_last_marked_client = client;
        g_last_marked_text = [s copy];
    } else {
        g_last_marked_client = nil;
        g_last_marked_text = nil;
    }
    g_discarded_client = nil;
    g_discarded_marked = nil;
    client_query_state(client, &hm1, &sel1, NULL);
    ime_diag("mrk cls=%s hm=%d->%d sel=(%ld,%lu)->(%ld,%lu) sLen=%lu pLen=%lu dLen=%lu act=%s repl=(%ld,%lu)",
             object_getClassName(client), hm0 ? 1 : 0, hm1 ? 1 : 0,
             range_loc_log(sel0), (unsigned long)sel0.length,
             range_loc_log(sel1), (unsigned long)sel1.length,
             (unsigned long)s.length, pLen, dLen, act,
             range_loc_log(repl), (unsigned long)repl.length);
}

void henge_tl_app_unmark_text(void) {
    id client = active_text_client();
    SEL sel = NSSelectorFromString(@"unmarkText");
    if (client && [client respondsToSelector:sel])
        ((void (*)(id, SEL))objc_msgSend)(client, sel);
    clear_ime_tracking();
}

void henge_tl_app_key_sync(int down, unsigned short keycode, const char *chars, unsigned long flags) {
    if (down) clear_ime_tracking();
    NSWindow *w = NSApp.keyWindow ?: shown().lastObject;
    if (!w || !NSApp) return;
    @autoreleasepool {
        NSPoint loc = [w mouseLocationOutsideOfEventStream];
        NSString *c = chars ? [NSString stringWithUTF8String:chars] : @"";
        if (!c) c = @"";
        NSEvent *ev = [[NSEvent hk_eventWithType:(down ? NSEventTypeKeyDown : NSEventTypeKeyUp)
                                          window:w
                                        location:loc
                                       modifiers:(NSEventModifierFlags)flags
                                      clickCount:0
                                          button:0]
            hk_withKeyCode:keycode characters:c unmodified:c repeat:NO];
        if (ev) [NSApp sendEvent:ev];
    }
}

void henge_tl_app_backspace_sync(void) {
    id client = active_text_client();
    BOOL hm0 = NO;
    NSRange sel0 = NSMakeRange(NSNotFound, 0);
    if (client) client_query_state(client, &hm0, &sel0, NULL);
    henge_tl_app_key_sync(1, 51, "\x7f", 0);
    henge_tl_app_key_sync(0, 51, "\x7f", 0);
    /* iOS hardware Korean IME composes syllables via deleteBackward + insertText (no markedText).
       When Omnibox inline autocomplete highlights a suffix (sel0.location > 0 && sel0.length > 0),
       the first Backspace only clears that highlighted selection and leaves the preceding syllable
       intact, causing every syllable to double. If the selection collapsed synchronously without
       moving the caret backward, send a second Backspace to delete the replaced character. */
    if (client && !hm0 && sel0.location != NSNotFound && sel0.location > 0 &&
        sel0.length > 0 && sel0.length != NSNotFound) {
        NSRange sel1 = NSMakeRange(NSNotFound, 0);
        client_query_state(client, NULL, &sel1, NULL);
        if (sel1.location == sel0.location && sel1.length == 0) {
            henge_tl_app_key_sync(1, 51, "\x7f", 0);
            henge_tl_app_key_sync(0, 51, "\x7f", 0);
            NSRange sel2 = NSMakeRange(NSNotFound, 0);
            client_query_state(client, NULL, &sel2, NULL);
            ime_diag("bs cls=%s sel=(%ld,%lu)->(%ld,%lu)->(%ld,%lu) extra=1",
                     object_getClassName(client),
                     range_loc_log(sel0), (unsigned long)sel0.length,
                     range_loc_log(sel1), (unsigned long)sel1.length,
                     range_loc_log(sel2), (unsigned long)sel2.length);
        }
    }
}

/* ---- the menu bar's menus, for MacScreenView's menu button ---- */

static NSArray *menu_items(NSMenu *menu, NSArray<NSNumber *> *path, int depth) {
    if (depth) [menu hk_prepare]; /* menuNeedsUpdate: (menus filled as they open) and the items' enabling */
    NSMutableArray *out = [NSMutableArray array];
    NSArray<NSMenuItem *> *items = menu.itemArray;
    for (NSUInteger i = 0; i < items.count; i++) {
        NSMenuItem *it = items[i];
        if (it.isHidden || ([it respondsToSelector:NSSelectorFromString(@"isAlternate")] && ((BOOL (*)(id, SEL))objc_msgSend)(it, NSSelectorFromString(@"isAlternate")))) continue;
        NSArray *here = [path arrayByAddingObject:@(i)];
        if (it.isSeparatorItem) {
            [out addObject:@{@"separator" : @YES, @"path" : here}];
            continue;
        }
        NSString *title = it.title ?: @"";
        if (!depth && i == 0 && it.submenu) /* the application menu: titled with the app's name */
            title = [[g_app lastPathComponent] stringByDeletingPathExtension] ?: title;
        if (!title.length) continue;
        NSMutableDictionary *d = [@{@"title" : title, @"enabled" : @(it.isEnabled || (!depth && it.submenu)), @"state" : @(it.state),
                                    @"path" : here} mutableCopy];
        if (it.submenu && depth < 4) d[@"children"] = menu_items(it.submenu, here, depth + 1);
        [out addObject:d];
    }
    if (depth && menu == NSApp.windowsMenu) {
        NSWindow *key = nil;
        NSArray<NSWindow *> *ws = top_windows_sorted(&key);
        if (ws.count) {
            NSDictionary *last = out.lastObject;
            if (last && ![last[@"separator"] boolValue])
                [out addObject:@{@"separator" : @YES, @"path" : path}];
            for (NSUInteger i = 0; i < ws.count; i++) {
                NSWindow *w = ws[i];
                NSString *t = w.title.length ? w.title : [NSString stringWithFormat:@"Window %lu", (unsigned long)(i + 1)];
                [out addObject:@{
                    @"title" : t,
                    @"enabled" : @YES,
                    @"state" : @(w == key ? 1 : 0),
                    @"window" : @(w.windowNumber),
                }];
            }
        }
    }
    return out;
}

const void *henge_tl_app_main_menu(void) {
    NSMenu *bar = NSApp.mainMenu;
    if (!bar.numberOfItems) return NULL;
    @autoreleasepool {
        return (__bridge_retained const void *)menu_items(bar, @[], 0);
    }
}

void henge_tl_app_menu_choose(const int *path, int depth) {
    NSMenu *menu = NSApp.mainMenu;
    for (int d = 0; menu && d < depth; d++) {
        NSMenuItem *it = [menu itemAtIndex:path[d]];
        if (!it) return;
        if (d == depth - 1) {
            if (getenv("HK_LOG_EVENTS")) fprintf(stderr, "henge: tl: menu bar item \"%s\" chosen\n", it.title.UTF8String);
            if (!it.isEnabled) return;
            /* sent from the app's run loop, as a menu's action is, not from inside iOS's menu callback */
            NSMenu *m = menu;
            NSInteger at = path[d];
            CFRunLoopPerformBlock(CFRunLoopGetMain(), kCFRunLoopCommonModes, ^{ [m performActionForItemAtIndex:at]; });
            CFRunLoopWakeUp(CFRunLoopGetMain());
            return;
        }
        menu = it.submenu;
    }
}
