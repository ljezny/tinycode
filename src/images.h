/* images.h - image attachments (png/jpeg/gif/webp) for vision models */
#ifndef TC_IMAGES_H
#define TC_IMAGES_H

#include <stddef.h>
#include "buf.h"
#include "json.h"

/* Largest raw image sent as-is (base64 must stay under 5 MB). */
#define IMAGE_MAX_BYTES (3700 * 1024)

/* Media type from magic bytes, or NULL if not a supported image. */
const char *image_mime(const unsigned char *data, size_t len);
/* Does the path have an image file extension? */
int image_has_ext(const char *path);
/* Is the file an image we can send (checks magic bytes)? */
int image_file_ok(const char *path);
void base64_encode(buf_t *out, const unsigned char *data, size_t len);

/* Load a file as an Anthropic image content block. Downscales with sips
   (macOS) when too large. info gets e.g. "png, 120 KB". NULL on error. */
json_value *image_block_load(const char *path, char *info, size_t infolen,
                             char *err, size_t errlen);

/* Find image references in user text: "@path", quoted or backslash-escaped
   paths (drag & drop) and bare paths to existing image files. Each found
   image is appended to blocks. Returns number of images attached. */
int image_extract(const char *text, json_value *blocks, buf_t *notes);

/* Save the clipboard image to path (macOS osascript, xclip, wl-paste).
   0 on success. */
int image_from_clipboard(const char *path, char *err, size_t errlen);

#endif
