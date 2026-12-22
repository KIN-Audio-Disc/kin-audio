/* Generated from catalog/schema/kin-release-song-1.json; do not edit. */
#ifndef KIN_RELEASE_SONG_H
#define KIN_RELEASE_SONG_H

#include <stddef.h>
#include <stdint.h>

#define KIN_RELEASE_SONG_SCHEMA_ID "kin-release-song/1"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum kin_audio_codec {
    KIN_AUDIO_CODEC_NONE = 0,
    KIN_AUDIO_CODEC_MP3 = 1,
    KIN_AUDIO_CODEC_WAV = 2,
    KIN_AUDIO_CODEC_FLAC = 3,
    KIN_AUDIO_CODEC_AAC = 4,
    KIN_AUDIO_CODEC_OPUS = 5,
    KIN_AUDIO_CODEC_VORBIS = 6,
    KIN_AUDIO_CODEC_ALAC = 7
} kin_audio_codec;

typedef enum kin_bits_per_sample {
    KIN_BITS_PER_SAMPLE_8 = 8,
    KIN_BITS_PER_SAMPLE_16 = 16,
    KIN_BITS_PER_SAMPLE_24 = 24,
    KIN_BITS_PER_SAMPLE_32 = 32
} kin_bits_per_sample;

typedef enum kin_credit_role {
    KIN_CREDIT_ROLE_PRODUCER = 0,
    KIN_CREDIT_ROLE_WRITER = 1,
    KIN_CREDIT_ROLE_USER = 2
} kin_credit_role;

typedef enum kin_cover_art_kind {
    KIN_COVER_ART_KIND_MEDALLION = 0,
    KIN_COVER_ART_KIND_TILE = 1
} kin_cover_art_kind;

#define KIN_CANON_COVER_ART_FMT 1U

typedef struct kin_canon_text {
    const char *canon;
    const char *fold;
} kin_canon_text;

typedef struct kin_canon_cover_art {
    kin_cover_art_kind kind;
    const char *sha256;
    int64_t w;
    int64_t h;
    uint8_t fmt;
    int64_t bytes;
} kin_canon_cover_art;

typedef struct kin_canon_released {
    uint16_t y;
    uint8_t m;
    uint8_t d;
} kin_canon_released;

typedef struct kin_canon_cover {
    const char *sha256;
    const kin_canon_cover_art *art;
    size_t art_len;
} kin_canon_cover;

typedef struct kin_canon_artist {
    kin_canon_text name;
    uint64_t order;
} kin_canon_artist;

typedef struct kin_canon_credit {
    kin_credit_role role;
    const kin_canon_text *role_name; /* optional: NULL when absent */
    kin_canon_text name;
} kin_canon_credit;

typedef struct kin_canon_identifiers {
    const char *isrc; /* optional: NULL when absent */
    const char *iswc; /* optional: NULL when absent */
} kin_canon_identifiers;

typedef struct kin_canon_audio {
    kin_audio_codec codec;
    uint8_t channels;
    uint32_t sample_rate_hz;
    uint8_t has_bits_per_sample;
    kin_bits_per_sample bits_per_sample;
    uint32_t asset_id;
    const char *sha256; /* optional: NULL when absent */
    const char *key; /* optional: NULL when absent */
    uint8_t has_bytes;
    uint64_t bytes;
} kin_canon_audio;

typedef struct kin_canon_source_ref {
    const char *system;
    const char *key;
} kin_canon_source_ref;

typedef struct kin_canon_id3 {
    const char *id;
    uint8_t encoding;
    const char *language;
    const char *description;
    uint8_t flags;
    const char *value_base64;
} kin_canon_id3;

typedef struct kin_canon_provenance {
    const kin_canon_source_ref *source_refs;
    size_t source_refs_len;
    const kin_canon_id3 *id3;
    size_t id3_len;
} kin_canon_provenance;

typedef struct kin_canon_custom {
    const char *name;
    const char *value;
} kin_canon_custom;

typedef struct kin_song {
    uint32_t release_id;
    uint16_t track_no;
    kin_canon_text title;
    kin_canon_text line;
    uint64_t duration_s;
    const kin_canon_artist *artists;
    size_t artists_len;
    const kin_canon_credit *credits;
    size_t credits_len;
    const char **tags;
    size_t tags_len;
    kin_canon_identifiers identifiers;
    kin_canon_audio audio;
    kin_canon_provenance provenance;
    const kin_canon_custom *custom;
    size_t custom_len; /* optional: NULL custom means absent */
} kin_song;

typedef struct kin_release {
    uint32_t release_id;
    kin_canon_text title;
    kin_canon_text display_artist;
    const kin_canon_text *label; /* optional: NULL when absent */
    const kin_canon_released *released; /* optional: NULL when absent */
    const kin_canon_cover *cover; /* optional: NULL when absent */
} kin_release;

typedef struct kin_release_song {
    const char *schema;
    kin_release release;
    const kin_song *songs;
    size_t songs_len;
} kin_release_song;

#ifdef __cplusplus
}
#endif

#endif /* KIN_RELEASE_SONG_H */
