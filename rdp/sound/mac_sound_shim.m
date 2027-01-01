/* Captures what a Mac plays with ScreenCaptureKit, while somebody listens.
 *
 * One counted hub turns it into 44.1 kHz 16-bit stereo and hands it to each client's bounded ring, with a pipe
 * that can be read while something waits. */
#import <AVFAudio/AVFAudio.h>
#import <CoreGraphics/CoreGraphics.h>
#import <ScreenCaptureKit/ScreenCaptureKit.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

enum {
    RATE = 44100,
    CAPTURE_RATE = 48000,
    FRAME = 4,
    RING = RATE * FRAME * 120 / 1000,          /* 120 ms, so that a slow client hears no old sound */
    GRACE_FRAMES = RATE * 160 / 1000,          /* so much silence ends the stream */
    MAX_LISTENERS = 64
};

@class RPHub;

typedef struct rp_listener {
    void *hub;
    int pipe[2];
    pthread_mutex_t lock;
    uint8_t ring[RING];
    size_t head, len;
    int pending_close, signaled;
} rp_listener;

@interface RPHub : NSObject <SCStreamOutput, SCStreamDelegate>
@end

@implementation RPHub {
@public
    dispatch_queue_t control, samples; /* starting and stopping; the sound itself */
    SCStream *stream;                  /* only for `control` */
    AVAudioConverter *converter;       /* the rest up to the blank line only for `samples` */
    BOOL active;
    size_t silence;

    pthread_mutex_t lock;
    rp_listener *listeners[MAX_LISTENERS];
    size_t count;
}

static void push(rp_listener *l, const uint8_t *data, size_t n, int close_now) {
    pthread_mutex_lock(&l->lock);
    if (n > RING) {
        data += n - RING;
        n = RING;
    }
    if (l->len + n > RING) {
        size_t drop = l->len + n - RING;
        l->head = (l->head + drop) % RING;
        l->len -= drop;
    }
    if (n) {
        size_t tail = (l->head + l->len) % RING, part = MIN(n, RING - tail);
        memcpy(l->ring + tail, data, part);
        memcpy(l->ring, data + part, n - part);
        l->len += n;
    }
    if (close_now) l->pending_close = 1;
    if (!l->signaled && (l->len || l->pending_close)) l->signaled = write(l->pipe[1], "", 1) == 1;
    pthread_mutex_unlock(&l->lock);
}

- (void)share:(const uint8_t *)data size:(size_t)n close:(int)close_now {
    pthread_mutex_lock(&lock);
    for (size_t i = 0; i < count; i++) push(listeners[i], data, n, close_now);
    pthread_mutex_unlock(&lock);
}

- (void)hear:(const int16_t *)pcm frames:(size_t)frames {
    BOOL quiet = YES;
    for (size_t i = 0; i < frames * 2 && quiet; i++) quiet = pcm[i] >= -2 && pcm[i] <= 2;
    if (!quiet) {
        active = YES;
        silence = 0;
    } else {
        silence += frames;
    }
    if (!active) return;
    BOOL ends = silence >= GRACE_FRAMES;
    if (ends) active = NO;
    [self share:(const uint8_t *)pcm size:ends ? 0 : frames * FRAME close:ends];
}

- (void)stream:(SCStream *)s didOutputSampleBuffer:(CMSampleBufferRef)sample ofType:(SCStreamOutputType)type {
    (void)s;
    if (type != SCStreamOutputTypeAudio) return;
    const AudioStreamBasicDescription *is = CMAudioFormatDescriptionGetStreamBasicDescription(CMSampleBufferGetFormatDescription(sample));
    AVAudioFrameCount frames = (AVAudioFrameCount)CMSampleBufferGetNumSamples(sample);
    if (!is || !frames) return;
    AVAudioFormat *from = [[AVAudioFormat alloc] initWithStreamDescription:is];
    if (!converter || ![converter.inputFormat isEqual:from]) {
        AVAudioFormat *to = [[AVAudioFormat alloc] initWithCommonFormat:AVAudioPCMFormatInt16 sampleRate:RATE channels:2 interleaved:YES];
        converter = [[AVAudioConverter alloc] initFromFormat:from toFormat:to];
        if (!converter) return;
    }
    AVAudioPCMBuffer *in = [[AVAudioPCMBuffer alloc] initWithPCMFormat:from frameCapacity:frames];
    in.frameLength = frames;
    if (CMSampleBufferCopyPCMDataIntoAudioBufferList(sample, 0, (int32_t)frames, in.mutableAudioBufferList) != noErr) return;
    AVAudioFrameCount room = (AVAudioFrameCount)((double)frames * RATE / from.sampleRate) + 64;
    AVAudioPCMBuffer *out = [[AVAudioPCMBuffer alloc] initWithPCMFormat:converter.outputFormat frameCapacity:room];
    __block BOOL given = NO;
    AVAudioConverterOutputStatus status = [converter convertToBuffer:out error:nil withInputFromBlock:^AVAudioBuffer *(AVAudioPacketCount n, AVAudioConverterInputStatus *has) {
        (void)n;
        *has = given ? AVAudioConverterInputStatus_NoDataNow : AVAudioConverterInputStatus_HaveData;
        if (given) return nil;
        given = YES;
        return in;
    }];
    if (status != AVAudioConverterOutputStatus_Error && out.frameLength) [self hear:out.int16ChannelData[0] frames:out.frameLength];
}

- (void)stream:(SCStream *)s didStopWithError:(NSError *)error {
    (void)error;
    dispatch_async(control, ^{ if (self->stream == s) self->stream = nil; });
}

/* Captures only while somebody listens. Runs on `control`. */
- (void)update {
    pthread_mutex_lock(&lock);
    BOOL wanted = count > 0;
    pthread_mutex_unlock(&lock);
    if (!wanted && stream) {
        SCStream *old = stream;
        stream = nil;
        [old stopCaptureWithCompletionHandler:^(NSError *error) { (void)error; }];
    }
    if (!wanted || stream) return;
    dispatch_semaphore_t done = dispatch_semaphore_create(0);
    __block SCDisplay *display = nil;
    [SCShareableContent getShareableContentWithCompletionHandler:^(SCShareableContent *content, NSError *error) {
        (void)error;
        display = content.displays.firstObject;
        dispatch_semaphore_signal(done);
    }];
    if (dispatch_semaphore_wait(done, dispatch_time(DISPATCH_TIME_NOW, 5 * NSEC_PER_SEC)) != 0 || !display) return;
    SCStreamConfiguration *setup = [SCStreamConfiguration new];
    setup.capturesAudio = YES;
    setup.excludesCurrentProcessAudio = YES;
    setup.sampleRate = CAPTURE_RATE;
    setup.channelCount = 2;
    /* A stream always has pictures, which nobody takes here. */
    setup.width = 2;
    setup.height = 2;
    setup.minimumFrameInterval = CMTimeMake(1, 1);
    SCContentFilter *all = [[SCContentFilter alloc] initWithDisplay:display excludingWindows:@[]];
    SCStream *fresh = [[SCStream alloc] initWithFilter:all configuration:setup delegate:self];
    if (![fresh addStreamOutput:self type:SCStreamOutputTypeAudio sampleHandlerQueue:samples error:nil]) return;
    stream = fresh;
    [fresh startCaptureWithCompletionHandler:^(NSError *error) {
        if (error) dispatch_async(self->control, ^{ if (self->stream == fresh) self->stream = nil; });
    }];
}

- (void)dealloc { pthread_mutex_destroy(&lock); }
@end

static RPHub *of(void *h) { return (__bridge RPHub *)h; }

void *rp_open(void) {
    @autoreleasepool {
        RPHub *h = [RPHub new];
        pthread_mutex_init(&h->lock, NULL);
        h->control = dispatch_queue_create("rdp.sound.control", NULL);
        h->samples = dispatch_queue_create("rdp.sound.samples", dispatch_queue_attr_make_with_qos_class(NULL, QOS_CLASS_USER_INTERACTIVE, 0));
        return (__bridge_retained void *)h;
    }
}

void rp_close(void *h) { if (h) CFRelease(h); }

int32_t rp_ready(void *h) { (void)h; return CGPreflightScreenCaptureAccess(); }

static void changed(RPHub *h) { dispatch_async(h->control, ^{ @autoreleasepool { [h update]; } }); }

rp_listener *rp_listen(void *hub) {
    RPHub *h = of(hub);
    rp_listener *l = calloc(1, sizeof *l);
    if (!l) return NULL;
    if (pipe(l->pipe) != 0) {
        free(l);
        return NULL;
    }
    for (int i = 0; i < 2; i++) {
        fcntl(l->pipe[i], F_SETFL, O_NONBLOCK);
        fcntl(l->pipe[i], F_SETFD, FD_CLOEXEC);
    }
    pthread_mutex_init(&l->lock, NULL);
    pthread_mutex_lock(&h->lock);
    BOOL fits = h->count < MAX_LISTENERS;
    if (fits) h->listeners[h->count++] = l;
    pthread_mutex_unlock(&h->lock);
    if (!fits) {
        for (int i = 0; i < 2; i++) close(l->pipe[i]);
        pthread_mutex_destroy(&l->lock);
        free(l);
        return NULL;
    }
    l->hub = (void *)CFRetain(hub);
    changed(h);
    return l;
}

void rp_listener_close(rp_listener *l) {
    if (!l) return;
    RPHub *h = of(l->hub);
    pthread_mutex_lock(&h->lock);
    for (size_t i = 0; i < h->count; i++) {
        if (h->listeners[i] != l) continue;
        h->listeners[i] = h->listeners[--h->count];
        break;
    }
    pthread_mutex_unlock(&h->lock);
    changed(h);
    for (int i = 0; i < 2; i++) close(l->pipe[i]);
    pthread_mutex_destroy(&l->lock);
    CFRelease(l->hub);
    free(l);
}

int32_t rp_listener_fd(rp_listener *l) { return l->pipe[0]; }
int32_t rp_listener_wait(rp_listener *l, int32_t timeout_ms) { (void)l; (void)timeout_ms; return -1; }
void rp_listener_wake(rp_listener *l) { (void)l; }

/* Takes what waits. The pipe stays readable while there is more. */
uint64_t rp_listener_read(rp_listener *l, uint8_t *out, size_t cap, int32_t *closed) {
    char old[16];
    pthread_mutex_lock(&l->lock);
    size_t n = MIN(l->len, cap - cap % FRAME), part = MIN(n, RING - l->head);
    memcpy(out, l->ring + l->head, part);
    memcpy(out + part, l->ring, n - part);
    l->head = (l->head + n) % RING;
    l->len -= n;
    *closed = !l->len && l->pending_close;
    if (*closed) l->pending_close = 0;
    if (!l->len && !l->pending_close && l->signaled) {
        while (read(l->pipe[0], old, sizeof old) > 0) {}
        l->signaled = 0;
    }
    pthread_mutex_unlock(&l->lock);
    return n;
}
