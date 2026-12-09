/* pluginredact - every word a plugin says is redacted before it is written
 * anywhere (ADR-0054, the design's section 10): a log line, a failure's
 * reason, a plan's note. The whole text is redacted first and cut to its
 * length afterwards, so a secret that straddles a limit is gone before the
 * cut could split it.
 *
 * The patterns are the secret and the forms a portal asks for: itself;
 * percent-encoded, as curl writes it; base64, in either alphabet, with or
 * without padding; and hex - with both cases of the letters where there are
 * two. Pure logic: nothing here reads a document or a file.
 * Original code, MIT.
 */
#ifndef PLUGINREDACT_H
#define PLUGINREDACT_H

#include <stddef.h>

#include "pluginmanifest.h"

/* A manifest has at most 16 fields and a secret is at most 256 bytes. A
 * secret takes at most nine forms - itself, two percent, four base64, two
 * hex - and the longest is a percent one, three characters to a byte. */
#define REDACT_PATTERNS_MAX (PLUGIN_FIELDS_MAX * 9)
#define REDACT_POOL (PLUGIN_FIELDS_MAX * (PLUGIN_TEXT_MAX * 17 + 64))
#define REDACT_STRING_MAX 65536  /* the longest string a JSON text may hold here */

struct redact_set {
    char pool[REDACT_POOL];                 /* the patterns, each ending in a NUL */
    size_t off[REDACT_PATTERNS_MAX];
    size_t len[REDACT_PATTERNS_MAX];
    int n;                                  /* the longest first */
};

/* The patterns of `count` secrets, each `lens[i]` bytes. 0, or -1 when one is
 * under four bytes (too short to redact without turning a line into
 * asterisks) or they do not fit: the caller must then not write a word. */
int redact_make(struct redact_set *rs, const char *const *secrets, const int *lens, int count);

/* Every pattern in `text` becomes four asterisks: the new length. Nothing
 * gets longer. */
size_t redact_text(const struct redact_set *rs, char *text, size_t len);

/* The same, in the string values of a JSON text alone and never in its keys:
 * a secret that is spelled like a key, like true or like null is no leak, and
 * a plan that lost its shape would be refused for the wrong reason. The text
 * is as the tree's writer leaves it (netjson). The new length, or (size_t)-1
 * when a string does not hold what it redacted to: the caller refuses it. */
size_t redact_json(const struct redact_set *rs, char *text, size_t len);

#endif /* PLUGINREDACT_H */
