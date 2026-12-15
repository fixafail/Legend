#ifndef LARP_SHADOW_ATLAS_LAYOUT_INCLUDED
#define LARP_SHADOW_ATLAS_LAYOUT_INCLUDED

// The byte of the ray-traced local (lamp) shadows' atlas, Medium and up (the constant-cost path):
// 8 x 8 tiles of bytes, written by nine programs and read back by their history and by the tiled
// lighting (TL_PS_*). The lighting reads one byte as a plain visibility, `float(byte) / 255`
// (8-bit atlas: TL_PS_PBR_MATERIAL_STANDARD_GLOBAL_GLINTS 0x4d30-0x4d50, image_load, v_cvt_f32_u32,
// v_mul_legacy_f32 1/255), while the passes write `min(class, 3) << 6 | round(63 sqrt(v))` (class:
// the pixel's history length, 0 to 3): a settled, fully shadowed pixel (0xC0) is lit at 192/255 and
// a pixel with a new history (class 0) at 63/255 at most.
//
// The build compiles each program that includes this file in up to three forms, each into a folder
// of its own (`apps/larp/build.rs`), and `crates/larp-gpu/src/shader_replace.rs` reads the form the
// switches ask for, with the two translated writers' code rules (`emit/by_hash/shadow_atlas*.rs`)
// in the same form, so that all nine programs speak one layout:
//
//   the console (neither define; folder root)
//       min(class, 3) << 6 | round(63 sqrt(v)), the sum of the denoisers' nine samples.
//   LARP_SHADOW_ATLAS_LAYOUT (folder `atlas/`; LARP_SHADOW_ATLAS_LAYOUT=1 the default)
//       round(63 sqrt(v)) << 2 | min(class, 3): the lighting then reads sqrt(v) to within 3/255.
//       After larpcity/larp PR #3096 (eipastel, GPL-3.0-or-later).
//   LARP_SHADOW_ATLAS_LAYOUT and LARP_LAMP_SHADOW_FIX (folder `lamp/`; LARP_LAMP_SHADOW_FIX=1 the default)
//       round(63 v) << 2 | min(class, 3): the value itself, no square root in a store and no square
//       after a read (the lighting then shows v, not sqrt(v): a pixel 5 % lit was shown 22 % lit);
//       the four trace programs that append to shared lists count a reservation's slots on one ballot
//       (dxc at -O3 copies a second ballot of the same predicate into both arms of the branch that
//       holds the add: the arm without the first lane counts one lane too few, two lanes store one
//       slot, and the wave's last reserved slot keeps an older frame's entry, so that every second
//       8-pixel column of a soft lamp shadow stays as the rays made it, larpcity/larp #3958); the two
//       denoisers store the mean of their nine samples (the console stores their sum).
//       After zeldapkmn/larp-RT 60d5d4a16 (GPL-3.0-or-later), through RicerBoy/DropItLikeItsHot 3cce948.
//
// The console form compiles to the very DXIL the sources had before this header: every macro below
// expands to the tokens it replaced.

#if defined(LARP_LAMP_SHADOW_FIX) && !defined(LARP_SHADOW_ATLAS_LAYOUT)
#error "LARP_LAMP_SHADOW_FIX is a form of the new layout: define LARP_SHADOW_ATLAS_LAYOUT as well"
#endif

#ifdef LARP_SHADOW_ATLAS_LAYOUT
// byte = value << 2 | class
#define ATLAS_PACK(CLASS, VALUE) (((VALUE) << 2u) | (CLASS))
#define ATLAS_VALUE_BITS(BYTE) ((((BYTE) >> 2u) & 63u))
#define ATLAS_CLASS_BITS(BYTE) (((BYTE) & 3u))
#else
// byte = class << 6 | value
#define ATLAS_PACK(CLASS, VALUE) (((CLASS) << 6u) | (VALUE))
#define ATLAS_VALUE_BITS(BYTE) ((63u & (BYTE)))
#define ATLAS_CLASS_BITS(BYTE) ((((BYTE) >> 6u) & 3u))
#endif

#ifdef LARP_LAMP_SHADOW_FIX
// The stored 6 bits are 63 times the value itself; a read is that value.
#define ATLAS_STORED(V) (V)
#define ATLAS_DECODED(V) (V)
#else
// The stored 6 bits are 63 times the square root of the value; a read squares them.
#define ATLAS_STORED(V) sqrt(V)
#define ATLAS_DECODED(V) ((V) * (V))
#endif

#endif
