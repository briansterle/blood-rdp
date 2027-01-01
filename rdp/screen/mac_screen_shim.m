/* Captures the main display of a Mac with ScreenCaptureKit and plays input with CGEvent, for one thread.
 *
 * ScreenCaptureKit says what changed on a queue of its own. It leaves one byte in a pipe, so the caller can
 * sleep in poll. */
#import <AppKit/AppKit.h>
#import <IOKit/hidsystem/IOHIDLib.h>
#import <IOKit/hidsystem/IOHIDParameter.h>
#import <ScreenCaptureKit/ScreenCaptureKit.h>
#include <fcntl.h>
#include <math.h>
#include <pthread.h>
#include <stdint.h>
#include <unistd.h>

enum { MAX_PENDING = 256, WAIT_S = 5, POINTER_MS = 30, NOTCH = 120, NOTCH_POINTS = 30, FINE_PER_POINT = 12 };

typedef struct area { uint32_t x, y, w, h; } area;

@interface RSCapture : NSObject <SCStreamOutput, SCStreamDelegate>
@end

@implementation RSCapture {
@public
    SCStream *stream;
    SCStreamConfiguration *setup;
    dispatch_queue_t frames, looks;
    dispatch_semaphore_t first;
    CGDirectDisplayID display;
    int pipe[2];

    pthread_mutex_t lock; /* for all up to the next blank line */
    CVPixelBufferRef newest;
    area pending[MAX_PENDING];
    size_t count;
    BOOL signaled, has_first, lost, looking;
    CGRect content;
    double content_scale;
    BOOL moved_size;
    NSData *shape; /* of the pointer, as premultiplied BGRA */
    uint32_t shape_head[4];
    BOOL shape_changed;

    /* Only for the caller's thread. */
    uint32_t width, height;
    CGRect bounds; /* of the display, in points */
    CGEventFlags held;
    uint8_t down[256];
    uint32_t buttons;
    CGPoint at, click_at;
    int64_t clicks;
    double click_time;
    uint32_t click_button;
    int32_t rest[2];
    uint16_t high_surrogate;
}

/* Needs the lock. */
- (void)signal {
    if (signaled) return;
    signaled = YES;
    if (write(pipe[1], "", 1) < 0) return; /* a full pipe can be read already */
}

- (void)add:(area)a {
    if (count < MAX_PENDING) {
        pending[count++] = a;
        return;
    }
    area *l = &pending[MAX_PENDING - 1];
    uint32_t right = MAX(l->x + l->w, a.x + a.w), bottom = MAX(l->y + l->h, a.y + a.h);
    l->x = MIN(l->x, a.x);
    l->y = MIN(l->y, a.y);
    l->w = right - l->x;
    l->h = bottom - l->y;
}

- (void)stream:(SCStream *)s didOutputSampleBuffer:(CMSampleBufferRef)sample ofType:(SCStreamOutputType)type {
    if (type != SCStreamOutputTypeScreen) return;
    CVPixelBufferRef pixels = CMSampleBufferGetImageBuffer(sample);
    NSArray *all = (__bridge NSArray *)CMSampleBufferGetSampleAttachmentsArray(sample, false);
    NSDictionary *info = all.firstObject;
    if (!pixels || [info[SCStreamFrameInfoStatus] integerValue] != SCFrameStatusComplete) return;
    size_t w = CVPixelBufferGetWidth(pixels), h = CVPixelBufferGetHeight(pixels);
    CGRect shown = CGRectZero;
    if (info[SCStreamFrameInfoContentRect])
        CGRectMakeWithDictionaryRepresentation((__bridge CFDictionaryRef)info[SCStreamFrameInfoContentRect], &shown);
    double scale = [info[SCStreamFrameInfoContentScale] doubleValue];

    pthread_mutex_lock(&lock);
    if (has_first && (!CGRectEqualToRect(shown, content) || scale != content_scale)) moved_size = YES;
    content = shown;
    content_scale = scale;
    CVPixelBufferRef old = newest;
    newest = CVPixelBufferRetain(pixels);
    for (NSDictionary *one in info[SCStreamFrameInfoDirtyRects]) {
        CGRect r;
        if (!CGRectMakeWithDictionaryRepresentation((__bridge CFDictionaryRef)one, &r)) continue;
        r = CGRectIntersection(CGRectIntegral(r), CGRectMake(0, 0, w, h));
        if (CGRectIsEmpty(r)) continue;
        [self add:(area){(uint32_t)r.origin.x, (uint32_t)r.origin.y, (uint32_t)r.size.width, (uint32_t)r.size.height}];
    }
    if (count > 0 || moved_size) [self signal];
    BOOL is_first = !has_first;
    has_first = YES;
    pthread_mutex_unlock(&lock);
    if (old) CVPixelBufferRelease(old);
    if (is_first) dispatch_semaphore_signal(first);
    [self look];
}

- (void)stream:(SCStream *)s didStopWithError:(NSError *)error { [self end]; }

- (void)end {
    pthread_mutex_lock(&lock);
    lost = YES;
    [self signal];
    pthread_mutex_unlock(&lock);
    dispatch_semaphore_signal(first);
}

/* Nothing announces a new pointer, but it only changes after input or after something was drawn. */
- (void)look {
    pthread_mutex_lock(&lock);
    BOOL busy = looking;
    looking = YES;
    pthread_mutex_unlock(&lock);
    if (busy) return;
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, POINTER_MS * NSEC_PER_MSEC), looks, ^{
        @autoreleasepool { [self readPointer]; }
    });
}

- (void)readPointer {
    pthread_mutex_lock(&lock);
    looking = NO;
    pthread_mutex_unlock(&lock);
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
    NSCursor *now = [NSCursor currentSystemCursor];
#pragma clang diagnostic pop
    NSImage *image = now.image;
    if (!image) return;
    double scale = (double)setup.width / MAX(CGDisplayBounds(display).size.width, 1);
    size_t w = (size_t)lround(image.size.width * scale), h = (size_t)lround(image.size.height * scale);
    if (!w || !h || w > 384 || h > 384) return;
    NSMutableData *data = [NSMutableData dataWithLength:w * h * 4];
    CGColorSpaceRef colors = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
    CGContextRef c = CGBitmapContextCreate(data.mutableBytes, w, h, 8, w * 4, colors,
                                           kCGImageAlphaPremultipliedFirst | (CGBitmapInfo)kCGBitmapByteOrder32Little);
    CGColorSpaceRelease(colors);
    if (!c) return;
    CGRect whole = CGRectMake(0, 0, w, h);
    CGImageRef flat = [image CGImageForProposedRect:&whole context:[NSGraphicsContext graphicsContextWithCGContext:c flipped:NO] hints:nil];
    if (flat) CGContextDrawImage(c, CGRectMake(0, 0, w, h), flat);
    CGContextRelease(c);
    if (!flat) return;
    uint32_t head[4] = {(uint32_t)w, (uint32_t)h, (uint32_t)MIN(MAX(lround(now.hotSpot.x * scale), 0), (long)w - 1),
                        (uint32_t)MIN(MAX(lround(now.hotSpot.y * scale), 0), (long)h - 1)};
    pthread_mutex_lock(&lock);
    if (memcmp(head, shape_head, sizeof head) || ![shape isEqualToData:data]) {
        memcpy(shape_head, head, sizeof head);
        shape = data;
        shape_changed = YES;
        [self signal];
    }
    pthread_mutex_unlock(&lock);
}

- (void)dealloc {
    if (newest) CVPixelBufferRelease(newest);
    for (int i = 0; i < 2; i++) if (pipe[i] >= 0) close(pipe[i]);
    pthread_mutex_destroy(&lock);
}
@end

static RSCapture *of(void *s) { return (__bridge RSCapture *)s; }

/* The size in pixels, which a scaled display has more of than points. */
static BOOL measure(CGDirectDisplayID display, uint32_t *width, uint32_t *height) {
    CGDisplayModeRef mode = CGDisplayCopyDisplayMode(display);
    if (!mode) return NO;
    size_t w = CGDisplayModeGetPixelWidth(mode), h = CGDisplayModeGetPixelHeight(mode);
    CGDisplayModeRelease(mode);
    if (!w || !h || w > 65535 || h > 65535) return NO;
    *width = (uint32_t)w;
    *height = (uint32_t)h;
    return YES;
}

static dispatch_time_t patience(void) { return dispatch_time(DISPATCH_TIME_NOW, WAIT_S * NSEC_PER_SEC); }

static SCDisplay *find_display(CGDirectDisplayID id) {
    __block SCDisplay *found = nil;
    dispatch_semaphore_t done = dispatch_semaphore_create(0);
    [SCShareableContent getShareableContentWithCompletionHandler:^(SCShareableContent *content, NSError *error) {
        (void)error;
        for (SCDisplay *d in content.displays) if (d.displayID == id) found = d;
        dispatch_semaphore_signal(done);
    }];
    return dispatch_semaphore_wait(done, patience()) == 0 ? found : nil;
}

void rs_close(void *s) {
    if (!s) return;
    @autoreleasepool {
        RSCapture *c = (__bridge_transfer RSCapture *)s;
        dispatch_semaphore_t done = dispatch_semaphore_create(0);
        [c->stream stopCaptureWithCompletionHandler:^(NSError *error) { (void)error; dispatch_semaphore_signal(done); }];
        dispatch_semaphore_wait(done, patience());
        c->stream = nil;
    }
}

/* There is only one desktop to share, so the name has to be empty. */
void *rs_open(const uint8_t *name, size_t n, const uint8_t *cookie, size_t cookies) {
    (void)name; (void)cookie; (void)cookies;
    if (n) return NULL;
    @autoreleasepool {
        /* These show the question of macOS, which it asks only once. */
        if (!CGPreflightPostEventAccess()) CGRequestPostEventAccess();
        if (!CGPreflightScreenCaptureAccess() && !CGRequestScreenCaptureAccess()) return NULL;
        NSApplicationLoad();
        RSCapture *c = [RSCapture new];
        pthread_mutex_init(&c->lock, NULL);
        c->pipe[0] = c->pipe[1] = -1;
        c->display = CGMainDisplayID();
        if (pipe(c->pipe) != 0 || !measure(c->display, &c->width, &c->height)) return NULL;
        for (int i = 0; i < 2; i++) {
            fcntl(c->pipe[i], F_SETFL, O_NONBLOCK);
            fcntl(c->pipe[i], F_SETFD, FD_CLOEXEC);
        }
        SCDisplay *shown = find_display(c->display);
        if (!shown) return NULL;
        c->bounds = CGDisplayBounds(c->display);
        CGEventRef now = CGEventCreate(NULL);
        if (now) {
            c->at = CGEventGetLocation(now);
            CFRelease(now);
        }
        c->first = dispatch_semaphore_create(0);
        c->frames = dispatch_queue_create("rdp.screen.frames", dispatch_queue_attr_make_with_qos_class(NULL, QOS_CLASS_USER_INTERACTIVE, 0));
        c->looks = dispatch_queue_create("rdp.screen.pointer", NULL);
        SCStreamConfiguration *setup = [SCStreamConfiguration new];
        setup.width = c->width;
        setup.height = c->height;
        setup.pixelFormat = kCVPixelFormatType_32BGRA;
        setup.colorSpaceName = kCGColorSpaceSRGB;
        setup.showsCursor = NO;
        setup.minimumFrameInterval = kCMTimeZero;
        setup.queueDepth = 4;
        c->setup = setup;
        SCContentFilter *all = [[SCContentFilter alloc] initWithDisplay:shown excludingWindows:@[]];
        c->stream = [[SCStream alloc] initWithFilter:all configuration:setup delegate:c];
        if (![c->stream addStreamOutput:c type:SCStreamOutputTypeScreen sampleHandlerQueue:c->frames error:nil]) return NULL;
        [c->stream startCaptureWithCompletionHandler:^(NSError *error) {
            if (error) [c end];
        }];
        BOOL came = dispatch_semaphore_wait(c->first, patience()) == 0;
        pthread_mutex_lock(&c->lock);
        BOOL works = came && !c->lost;
        pthread_mutex_unlock(&c->lock);
        void *s = (__bridge_retained void *)c;
        if (works) return s;
        rs_close(s);
        return NULL;
    }
}

int32_t rs_fd(void *s) { return of(s)->pipe[0]; }
int32_t rs_wait(void *s, int32_t timeout_ms) { (void)s; (void)timeout_ms; return -1; }
void rs_wake(void *s) { (void)s; }
uint32_t rs_width(void *s) { return of(s)->width; }
uint32_t rs_height(void *s) { return of(s)->height; }

/* Has the stream deliver frames in the display's new size. */
static BOOL follow_size(RSCapture *c, uint32_t width, uint32_t height) {
    c->setup.width = width;
    c->setup.height = height;
    __block BOOL works = NO;
    dispatch_semaphore_t done = dispatch_semaphore_create(0);
    [c->stream updateConfiguration:c->setup completionHandler:^(NSError *error) {
        works = !error;
        dispatch_semaphore_signal(done);
    }];
    if (dispatch_semaphore_wait(done, patience()) != 0 || !works) return NO;
    c->width = width;
    c->height = height;
    c->bounds = CGDisplayBounds(c->display);
    return YES;
}

/* Writes what changed since the last call as x, y, width, height, without waiting, and returns how many
 * rectangles that is. -1: the display is gone. -2: it changed size. */
int64_t rs_collect(void *s, uint32_t *rects, size_t n) {
    @autoreleasepool {
        RSCapture *c = of(s);
        size_t room = n / 4, got = 0, taken = 0;
        char old[64];
        pthread_mutex_lock(&c->lock);
        while (read(c->pipe[0], old, sizeof old) > 0) {}
        c->signaled = NO;
        BOOL lost = c->lost, moved = c->moved_size;
        c->moved_size = NO;
        for (; taken < c->count && got < room; taken++) {
            area a = c->pending[taken];
            if (a.x >= c->width || a.y >= c->height) continue; /* from before the display got smaller */
            a.w = MIN(a.w, c->width - a.x);
            a.h = MIN(a.h, c->height - a.y);
            memcpy(rects + got++ * 4, &a, sizeof a);
        }
        memmove(c->pending, c->pending + taken, (c->count - taken) * sizeof(area));
        c->count -= taken;
        if (c->count) [c signal];
        pthread_mutex_unlock(&c->lock);
        if (lost) return -1;
        uint32_t width, height;
        if (moved && measure(c->display, &width, &height)) {
            c->bounds = CGDisplayBounds(c->display);
            if (width != c->width || height != c->height) return follow_size(c, width, height) ? -2 : -1;
        }
        return (int64_t)got;
    }
}

/* Copies the given rectangles of the newest frame into `pixels`, a picture of the whole display. */
int32_t rs_grab(void *s, const uint32_t *rects, size_t n, uint32_t *pixels, size_t count) {
    RSCapture *c = of(s);
    if (count < (size_t)c->width * c->height) return -1;
    for (size_t i = 0; i < n / 4; i++) {
        const uint32_t *r = rects + i * 4;
        if ((uint64_t)r[0] + r[2] > c->width || (uint64_t)r[1] + r[3] > c->height) return -1;
    }
    pthread_mutex_lock(&c->lock);
    CVPixelBufferRef frame = c->newest ? CVPixelBufferRetain(c->newest) : NULL;
    pthread_mutex_unlock(&c->lock);
    if (!frame) return -1;
    size_t w = CVPixelBufferGetWidth(frame), h = CVPixelBufferGetHeight(frame);
    if (CVPixelBufferLockBaseAddress(frame, kCVPixelBufferLock_ReadOnly) != kCVReturnSuccess) {
        CVPixelBufferRelease(frame);
        return -1;
    }
    const uint8_t *base = CVPixelBufferGetBaseAddress(frame);
    size_t stride = CVPixelBufferGetBytesPerRow(frame);
    for (size_t i = 0; i < n / 4; i++) {
        const uint32_t *r = rects + i * 4;
        /* A frame from before a change of size may be smaller. The next one brings the rest. */
        size_t right = MIN((size_t)r[0] + r[2], w), bottom = MIN((size_t)r[1] + r[3], h);
        for (size_t y = r[1]; y < bottom; y++) {
            const uint32_t *in = (const uint32_t *)(const void *)(base + y * stride);
            uint32_t *out = pixels + y * c->width;
            for (size_t x = r[0]; x < right; x++) out[x] = in[x] | 0xFF000000u;
        }
    }
    CVPixelBufferUnlockBaseAddress(frame, kCVPixelBufferLock_ReadOnly);
    CVPixelBufferRelease(frame);
    return 0;
}

/* If the pointer got a new shape since the last call, writes its width, height and the pixel that points to
 * `head` and its pixels to `pixels`, and returns 1. Returns 2 for one that does not fit. */
int32_t rs_cursor(void *s, uint32_t *head, size_t heads, uint32_t *pixels, size_t count) {
    RSCapture *c = of(s);
    if (heads < 4) return 0;
    int32_t result = 0;
    pthread_mutex_lock(&c->lock);
    if (c->shape_changed) {
        c->shape_changed = NO;
        size_t size = (size_t)c->shape_head[0] * c->shape_head[1];
        result = size <= count ? 1 : 2;
        if (result == 1) {
            memcpy(head, c->shape_head, sizeof c->shape_head);
            memcpy(pixels, c->shape.bytes, size * 4);
        }
    }
    pthread_mutex_unlock(&c->lock);
    return result;
}

/* The Mac's key for each key of Linux, plus 1. */
static const uint8_t KEYS[256] = {
    [1] = 54, [2] = 19, 20, 21, 22, 24, 23, 27, 29, 26, 30, 28, 25, 52, 49,          /* Esc, 1 to 0, -, =, Backspace, Tab */
    [16] = 13, 14, 15, 16, 18, 17, 33, 35, 32, 36, 34, 31, 37, 60,                   /* Q to P, [, ], Enter, left Ctrl */
    [30] = 1, 2, 3, 4, 6, 5, 39, 41, 38, 42, 40, 51, 57, 43,                         /* A to L, ;, ', `, left Shift, \ */
    [44] = 7, 8, 9, 10, 12, 46, 47, 44, 48, 45, 61, 68, 59, 50, 58,                  /* Z to /, right Shift, keypad *, left Alt, space, Caps Lock */
    [59] = 123, 121, 100, 119, 97, 98, 99, 101, 102, 110, 72, 108,                   /* F1 to F10, Num Lock, Scroll Lock */
    [71] = 90, 92, 93, 79, 87, 88, 89, 70, 84, 85, 86, 83, 66,                       /* keypad */
    [86] = 11, 104, 112, 95,                                                         /* the key beside left Shift, F11, F12, Ro */
    [92] = 105, [94] = 103, [96] = 77, 63, 76, 106, 62,                              /* Henkan, Muhenkan, keypad Enter, right Ctrl, keypad /, Print, right Alt */
    [102] = 116, 127, 117, 124, 125, 120, 126, 122, 115, 118,                        /* Home to Delete */
    [113] = 75, 74, 73, [117] = 82, [124] = 94, 56, 55, 111,                         /* sound, keypad =, Yen, Cmd, Menu */
    [183] = 106, 108, 114, 107, 65, 80, 81, 91,                                      /* F13 to F20 */
};

enum { KEY_CAPS = 57, MODIFIERS = kCGEventFlagMaskShift | kCGEventFlagMaskControl | kCGEventFlagMaskAlternate |
                                  kCGEventFlagMaskCommand | kCGEventFlagMaskAlphaShift | 0xFFFF };

/* What a modifier adds to events, with the bit that tells left from right. */
static CGEventFlags flag_of(uint8_t key) {
    switch (key) {
    case 59: return kCGEventFlagMaskControl | NX_DEVICELCTLKEYMASK;
    case 62: return kCGEventFlagMaskControl | NX_DEVICERCTLKEYMASK;
    case 56: return kCGEventFlagMaskShift | NX_DEVICELSHIFTKEYMASK;
    case 60: return kCGEventFlagMaskShift | NX_DEVICERSHIFTKEYMASK;
    case 58: return kCGEventFlagMaskAlternate | NX_DEVICELALTKEYMASK;
    case 61: return kCGEventFlagMaskAlternate | NX_DEVICERALTKEYMASK;
    case 55: return kCGEventFlagMaskCommand | NX_DEVICELCMDKEYMASK;
    case 54: return kCGEventFlagMaskCommand | NX_DEVICERCMDKEYMASK;
    default: return 0;
    }
}

/* Sets Caps Lock if `on` is 0 or 1, and returns what it was, or -1. */
static int caps_lock(int on) {
    io_connect_t port = 0;
    io_service_t service = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching(kIOHIDSystemClass));
    bool was = false;
    if (!service) return -1;
    kern_return_t opened = IOServiceOpen(service, mach_task_self(), kIOHIDParamConnectType, &port);
    IOObjectRelease(service);
    if (opened != KERN_SUCCESS) return -1;
    kern_return_t read = IOHIDGetModifierLockState(port, kIOHIDCapsLockState, &was);
    if (read == KERN_SUCCESS && on >= 0) IOHIDSetModifierLockState(port, kIOHIDCapsLockState, on != 0);
    IOServiceClose(port);
    return read == KERN_SUCCESS ? was : -1;
}

static void post_event(RSCapture *c, CGEventRef e) {
    if (!e) return;
    CGEventFlags caps = CGEventSourceFlagsState(kCGEventSourceStateHIDSystemState) & kCGEventFlagMaskAlphaShift;
    CGEventSetFlags(e, (CGEventGetFlags(e) & ~(CGEventFlags)MODIFIERS) | c->held | caps);
    CGEventPost(kCGHIDEventTap, e);
    CFRelease(e);
}

void rs_key(void *s, uint32_t code, int32_t down) {
    RSCapture *c = of(s);
    if (code < 8 || code >= 264 || !KEYS[code - 8]) return;
    uint8_t key = (uint8_t)(KEYS[code - 8] - 1);
    if (key == KEY_CAPS) {
        int was = down && !c->down[key] ? caps_lock(-1) : -1;
        if (was >= 0) caps_lock(!was);
        c->down[key] = down != 0;
        return;
    }
    if (down) c->held |= flag_of(key);
    else c->held &= ~flag_of(key);
    /* The other key of a pair may still be down. */
    for (uint8_t other = 54; other <= 62; other++) if (c->down[other] && (other != key || down)) c->held |= flag_of(other);
    CGEventRef e = CGEventCreateKeyboardEvent(NULL, key, down != 0);
    if (e && down && c->down[key]) CGEventSetIntegerValueField(e, kCGKeyboardEventAutorepeat, 1);
    c->down[key] = down != 0;
    post_event(c, e);
}

static CGMouseButton button_of(uint32_t button) {
    switch (button) {
    case 1: return kCGMouseButtonLeft;
    case 2: return kCGMouseButtonCenter;
    case 3: return kCGMouseButtonRight;
    case 8: return (CGMouseButton)3;
    default: return (CGMouseButton)4;
    }
}

void rs_move(void *s, int32_t x, int32_t y) {
    RSCapture *c = of(s);
    CGPoint to = {c->bounds.origin.x + x * c->bounds.size.width / c->width, c->bounds.origin.y + y * c->bounds.size.height / c->height};
    if (CGPointEqualToPoint(to, c->at)) return;
    CGEventType type = c->buttons & 2 ? kCGEventLeftMouseDragged : c->buttons & 8 ? kCGEventRightMouseDragged
                     : c->buttons ? kCGEventOtherMouseDragged : kCGEventMouseMoved;
    CGMouseButton button = c->buttons & 2 ? kCGMouseButtonLeft : c->buttons & 8 ? kCGMouseButtonRight : kCGMouseButtonCenter;
    CGEventRef e = CGEventCreateMouseEvent(NULL, type, to, button);
    if (e) {
        CGEventSetIntegerValueField(e, kCGMouseEventDeltaX, (int64_t)lround(to.x - c->at.x));
        CGEventSetIntegerValueField(e, kCGMouseEventDeltaY, (int64_t)lround(to.y - c->at.y));
    }
    c->at = to;
    post_event(c, e);
}

void rs_button(void *s, uint32_t button, int32_t down) {
    RSCapture *c = of(s);
    if (button > 9) return;
    /* macOS leaves it to whoever makes the events to count clicks. */
    if (down) {
        double now = NSProcessInfo.processInfo.systemUptime;
        BOOL again = button == c->click_button && now - c->click_time < NSEvent.doubleClickInterval &&
                     hypot(c->at.x - c->click_at.x, c->at.y - c->click_at.y) < 5;
        c->clicks = again ? c->clicks + 1 : 1;
        c->click_time = now;
        c->click_at = c->at;
        c->click_button = button;
        c->buttons |= 1u << button;
    } else {
        c->buttons &= ~(1u << button);
    }
    CGEventType type = button == 1   ? (down ? kCGEventLeftMouseDown : kCGEventLeftMouseUp)
                       : button == 3 ? (down ? kCGEventRightMouseDown : kCGEventRightMouseUp)
                                     : (down ? kCGEventOtherMouseDown : kCGEventOtherMouseUp);
    CGEventRef e = CGEventCreateMouseEvent(NULL, type, c->at, button_of(button));
    if (e) CGEventSetIntegerValueField(e, kCGMouseEventClickState, c->clicks);
    post_event(c, e);
}

static BOOL scrolls_naturally(void) {
    Boolean known = false;
    Boolean on = CFPreferencesGetAppBooleanValue(CFSTR("com.apple.swipescrolldirection"), kCFPreferencesAnyApplication, &known);
    return on || !known;
}

/* Whole notches come from a wheel. Everything finer comes from a trackpad, whose points the client counts as
 * FINE_PER_POINT each. */
void rs_wheel(void *s, int32_t delta, int32_t horizontal) {
    RSCapture *c = of(s);
    int32_t *rest = &c->rest[horizontal != 0], points;
    if (delta % NOTCH == 0) {
        points = delta / NOTCH * NOTCH_POINTS;
    } else {
        *rest += delta;
        points = *rest / FINE_PER_POINT;
        *rest -= points * FINE_PER_POINT;
    }
    if (!points) return;
    /* macOS turns vertical movement around for natural scrolling, which is up to the client's computer here. */
    if (!horizontal && scrolls_naturally()) points = -points;
    post_event(c, horizontal ? CGEventCreateScrollWheelEvent2(NULL, kCGScrollEventUnitPixel, 2, 0, -points, 0)
                       : CGEventCreateScrollWheelEvent2(NULL, kCGScrollEventUnitPixel, 1, points, 0, 0));
}

/* A Mac has no Num Lock. */
void rs_locks(void *s, int32_t num, int32_t caps) {
    (void)s; (void)num;
    int was = caps_lock(-1);
    if (was >= 0 && was != (caps != 0)) caps_lock(caps != 0);
}

/* Types one UTF-16 unit. The first half of a pair only waits for the second. */
void rs_unicode(void *s, uint32_t unit) {
    RSCapture *c = of(s);
    UniChar text[2] = {(UniChar)unit, 0};
    size_t n = 1;
    if (unit >= 0xD800 && unit < 0xDC00) {
        c->high_surrogate = (uint16_t)unit;
        return;
    }
    if (unit >= 0xDC00 && unit < 0xE000) {
        if (!c->high_surrogate) return;
        text[0] = c->high_surrogate;
        text[1] = (UniChar)unit;
        n = 2;
    }
    c->high_surrogate = 0;
    CGKeyCode key = unit == 8 ? 51 : unit == 9 ? 48 : unit == 10 || unit == 13 ? 36 : unit == 27 ? 53 : unit == 127 ? 117 : 0;
    if (unit < 32 && !key) return;
    for (int down = 1; down >= 0; down--) {
        CGEventRef e = CGEventCreateKeyboardEvent(NULL, key, down);
        if (e && !key) CGEventKeyboardSetUnicodeString(e, n, text);
        post_event(c, e);
    }
}

void rs_flush(void *s) { [of(s) look]; }
