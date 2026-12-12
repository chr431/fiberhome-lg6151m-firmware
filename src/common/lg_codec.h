/* lg_codec - the three encodings a portal asks a password in: base64, hex and
 * percent.
 *
 * One implementation for the host's v5.code, the runner's redaction and the
 * frame broker, so that what one writes the other reads.
 * Original code, MIT.
 */
#ifndef LG_CODEC_H
#define LG_CODEC_H

#include <stddef.h>

#define V5B64_PADDED 1u
#define V5B64_URL 2u

/* Encode `n` bytes into `out` as C text. 0 and the length, or -1 when `out`
 * does not hold it. */
int v5b64_encode(char *out, size_t outsz, const unsigned char *in, size_t n, unsigned flags);

/* Decode both alphabets, with or without padding, skipping the blanks a mailer
 * adds. 0 and the length, or -1 when the text is not base64. */
int v5b64_decode(const char *in, size_t n, char *out, size_t outsz);

/* Hex, lower-case by default and upper-case when `upper` is set; the decoder
 * takes both. 0 and the length, or -1. */
int v5hex_encode(char *out, size_t outsz, const unsigned char *in, size_t n, int upper);
int v5hex_decode(const char *in, size_t n, char *out, size_t outsz);

/* As curl writes a form: every byte but the unreserved ones (letters, digits
 * and - . _ ~) is a percent escape. `upper` picks the case of the escape's
 * letters; the decoder takes both. 0 and the length, or -1. */
int v5pct_encode(char *out, size_t outsz, const unsigned char *in, size_t n, int upper);
int v5pct_decode(const char *in, size_t n, char *out, size_t outsz);

#endif /* LG_CODEC_H */
