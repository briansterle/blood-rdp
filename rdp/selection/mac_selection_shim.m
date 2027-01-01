/* Watches and sets the clipboard of a Mac, for one thread.
 *
 * macOS does not announce changes, so a queue looks at the clipboard's change count now and then. It leaves a
 * byte in a pipe for the caller, who can sleep in poll. */
#import <AppKit/AppKit.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdint.h>
#include <unistd.h>

enum { TEXT, PICTURE, FILES, KINDS };
enum { LOOK_MS = 250, LEEWAY_MS = 100 };

@interface RXClipboard : NSObject
@end

@implementation RXClipboard {
@public
    NSPasteboard *board;
    dispatch_queue_t queue;
    dispatch_source_t timer;
    int pipe[2];
    uint64_t limits[KINDS];

    pthread_mutex_t lock; /* for the next two */
    NSInteger known;      /* the change count that the caller has seen or made */
    BOOL signaled;

    NSData *ready;
    uint32_t ready_kind;
    BOOL wanted;
}

- (void)look {
    NSInteger now = board.changeCount;
    pthread_mutex_lock(&lock);
    if (now != known && !signaled) signaled = write(pipe[1], "", 1) == 1;
    pthread_mutex_unlock(&lock);
}

/* Runs `change`, which is no news to the caller. */
- (void)own:(void (^)(void))change {
    pthread_mutex_lock(&lock);
    [board clearContents];
    change();
    known = board.changeCount;
    pthread_mutex_unlock(&lock);
}

/* Files come before their names, and text before a picture of it, as from a spreadsheet. */
- (void)fetch {
    NSArray<NSURL *> *files = [board readObjectsForClasses:@[NSURL.class] options:@{NSPasteboardURLReadingFileURLsOnlyKey : @YES}];
    if (files.count) {
        NSMutableString *list = [NSMutableString new];
        for (NSURL *file in files) [list appendFormat:@"%@\r\n", file.filePathURL.absoluteString];
        ready = [list dataUsingEncoding:NSUTF8StringEncoding];
        ready_kind = FILES;
    } else if ([board availableTypeFromArray:@[NSPasteboardTypeString]]) {
        ready = [[board stringForType:NSPasteboardTypeString] dataUsingEncoding:NSUTF8StringEncoding];
        ready_kind = TEXT;
    } else {
        ready = [board dataForType:NSPasteboardTypePNG];
        NSData *tiff = ready ? nil : [board dataForType:NSPasteboardTypeTIFF];
        if (tiff) ready = [[NSBitmapImageRep imageRepWithData:tiff] representationUsingType:NSBitmapImageFileTypePNG properties:@{}];
        ready_kind = PICTURE;
    }
    if (ready.length > limits[ready_kind]) ready = nil;
}

- (void)dealloc {
    for (int i = 0; i < 2; i++) if (pipe[i] >= 0) close(pipe[i]);
    pthread_mutex_destroy(&lock);
}
@end

static RXClipboard *of(void *s) { return (__bridge RXClipboard *)s; }

void *rx_open(const uint8_t *name, size_t n, const uint8_t *cookie, size_t cookies, uint64_t text_limit, uint64_t picture_limit,
              uint64_t files_limit) {
    (void)name; (void)cookie; (void)cookies;
    if (n) return NULL;
    @autoreleasepool {
        RXClipboard *c = [RXClipboard new];
        pthread_mutex_init(&c->lock, NULL);
        c->pipe[0] = c->pipe[1] = -1;
        c->limits[TEXT] = text_limit;
        c->limits[PICTURE] = picture_limit;
        c->limits[FILES] = files_limit;
        c->board = NSPasteboard.generalPasteboard;
        c->known = c->board.changeCount;
        if (pipe(c->pipe) != 0) return NULL;
        for (int i = 0; i < 2; i++) {
            fcntl(c->pipe[i], F_SETFL, O_NONBLOCK);
            fcntl(c->pipe[i], F_SETFD, FD_CLOEXEC);
        }
        c->queue = dispatch_queue_create("rdp.selection", dispatch_queue_attr_make_with_qos_class(NULL, QOS_CLASS_UTILITY, 0));
        c->timer = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0, c->queue);
        dispatch_source_set_timer(c->timer, DISPATCH_TIME_NOW, LOOK_MS * NSEC_PER_MSEC, LEEWAY_MS * NSEC_PER_MSEC);
        __weak RXClipboard *weak = c;
        dispatch_source_set_event_handler(c->timer, ^{ @autoreleasepool { [weak look]; } });
        dispatch_resume(c->timer);
        return (__bridge_retained void *)c;
    }
}

void rx_close(void *s) {
    if (!s) return;
    @autoreleasepool {
        RXClipboard *c = (__bridge_transfer RXClipboard *)s;
        dispatch_source_cancel(c->timer);
    }
}

int32_t rx_fd(void *s) { return of(s)->pipe[0]; }
int32_t rx_wait(void *s, int32_t timeout_ms) { (void)s; (void)timeout_ms; return -1; }
void rx_wake(void *s) { (void)s; }

/* Counts what is there already as news. */
void rx_look(void *s) {
    RXClipboard *c = of(s);
    pthread_mutex_lock(&c->lock);
    c->known = -1;
    pthread_mutex_unlock(&c->lock);
}

/* Returns the size of what somebody copied since the last call, which `rx_copy` hands out, or -1. */
int64_t rx_poll(void *s) {
    @autoreleasepool {
        RXClipboard *c = of(s);
        char old[16];
        pthread_mutex_lock(&c->lock);
        BOOL news = c->signaled;
        if (news) {
            while (read(c->pipe[0], old, sizeof old) > 0) {}
            c->signaled = NO;
            c->known = c->board.changeCount;
        }
        pthread_mutex_unlock(&c->lock);
        if (!news) return -1;
        [c fetch];
        return c->ready ? (int64_t)c->ready.length : -1;
    }
}

uint64_t rx_copy(void *s, uint8_t *out, size_t cap) {
    RXClipboard *c = of(s);
    size_t n = MIN(c->ready.length, cap);
    if (n) memcpy(out, c->ready.bytes, n);
    c->ready = nil;
    return n;
}

uint32_t rx_kind(void *s) { return of(s)->ready_kind; }

void rx_set(void *s, uint32_t kind, const uint8_t *data, size_t n, const uint8_t *more, size_t m) {
    (void)more; (void)m;
    RXClipboard *c = of(s);
    if (kind >= KINDS || n > c->limits[kind]) return;
    @autoreleasepool {
        if (kind == PICTURE) {
            NSData *png = [NSData dataWithBytes:data length:n];
            [c own:^{ [c->board setData:png forType:NSPasteboardTypePNG]; }];
            return;
        }
        NSString *text = [[NSString alloc] initWithBytes:data length:n encoding:NSUTF8StringEncoding];
        if (!text) return;
        if (kind == TEXT) {
            [c own:^{ [c->board setString:text forType:NSPasteboardTypeString]; }];
            return;
        }
        NSMutableArray<NSURL *> *files = [NSMutableArray new];
        for (NSString *line in [text componentsSeparatedByString:@"\r\n"]) {
            NSURL *file = line.length ? [NSURL URLWithString:line] : nil;
            if (file.isFileURL) [files addObject:file];
        }
        if (files.count) [c own:^{ [c->board writeObjects:files]; }];
    }
}

/* Handing out a picture later takes an application's main loop, which the server has not. So it is wanted now. */
void rx_promise(void *s) { of(s)->wanted = YES; }

int32_t rx_is_wanted(void *s) {
    BOOL wanted = of(s)->wanted;
    of(s)->wanted = NO;
    return wanted;
}

void rx_refuse(void *s) { (void)s; }
