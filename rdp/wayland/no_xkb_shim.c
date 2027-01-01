/* Stands in for libxkbcommon where there is no Wayland. */
#include <stdint.h>

uint32_t xkb_utf32_to_keysym(uint32_t character) { return character; }
