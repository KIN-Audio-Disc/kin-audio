/**
 * @file noctilio.h
 * @brief Noctilio — KIN's proprietary sound engine. Single entry point.
 *
 * Includes the domain headers (types, DSP, playback, codec) and the
 * embedded MP3 decoder (caller-supplied instance, no stdio, no heap).
 * For the spectral tile engine, include "noctilio/noctilio_tiles.h" as
 * well.
 *
 * noctilio_arena.h rides along because it carries a lifecycle entry point
 * (noctilio_init_with_arena) that substitutes for noctilio_init: a caller
 * that includes only noctilio.h must still be able to pick its storage.
 *
 * Proprietary — KIN Apollo510D Lite. All rights reserved.
 */

#ifndef NOCTILIO_H
#define NOCTILIO_H

#include "noctilio/noctilio_types.h"
#include "noctilio/noctilio_arena.h"
#include "noctilio/noctilio_dsp.h"
#include "noctilio/noctilio_playback.h"
#include "noctilio/noctilio_transport.h"
#include "noctilio/noctilio_codec.h"
#include "noctilio/noctilio_mp3.h"
#include "noctilio/noctilio_beat.h"
#include "noctilio/noctilio_pingpong.h"

#endif /* NOCTILIO_H */
