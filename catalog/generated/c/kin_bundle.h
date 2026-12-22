/* Generated from catalog/schema/kin-bundle-1.json; do not edit. */
#ifndef KIN_BUNDLE_H
#define KIN_BUNDLE_H

#include <stddef.h>
#include <stdint.h>

#define KIN_BUNDLE_SCHEMA_ID "kin-bundle/1"

#ifdef __cplusplus
extern "C" {
#endif

/* An open object whose members are defined by the owning schema. */
typedef struct kin_open_object {
    const char *json; /* canonical JSON text of the object */
} kin_open_object;

typedef struct kin_bundle_entry {
    const char *sha256;
    uint64_t bytes;
    const char *role;
    const char *media_type; /* optional: NULL when absent */
    const char *path; /* optional: NULL when absent */
    const kin_open_object *codec; /* optional: NULL when absent */
} kin_bundle_entry;

typedef struct kin_bundle {
    const char *schema;
    const kin_bundle_entry *entries;
    size_t entries_len;
} kin_bundle;

#ifdef __cplusplus
}
#endif

#endif /* KIN_BUNDLE_H */
