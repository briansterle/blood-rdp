/* A deterministic desktop picture. Frame n of a workload is a pure function
 * of (size, workload, seed, n), so a watcher can redraw any frame by itself
 * and compare it with what a client really shows. */
#pragma once
#include <stdint.h>

enum workload { IDLE, TYPING, SCROLL, DRAG, VIDEO, WORKLOADS };
typedef struct { int x, y, w, h; } Rect;
typedef struct Scene Scene;

int scene_workload(const char *name); /* -1 when unknown */
Scene *scene_new(int w, int h, int workload, uint64_t seed);

/* Draw frame n into px, w*h pixels of 0x00RRGGBB. Frame 0 is the same still
 * desktop for every workload; the workload itself starts with frame 1. */
void scene_render(const Scene *, int n, uint32_t *px);

/* Seconds after the start at which frame n (n >= 1) is due. */
double scene_due(const Scene *, int n, double fps);

/* The rectangles that differ between frame prev and frame n (n > prev). */
int scene_damage(const Scene *, int prev, int n, Rect out[64]);

/* Every frame n >= 1 carries its number as 24 black or white blocks: once where
 * little changes, eight times spread over the picture where much changes.
 * 2: all markers of frame n are on screen, 1: some of them, 0: none. */
int scene_shows(const Scene *, int n, const uint32_t *px, int stride);

/* Where the probe window sits. It is not part of the scene. */
Rect probe_window(int w, int h);
Rect probe_box(int w, int h);

uint64_t rng_next(uint64_t *state);
