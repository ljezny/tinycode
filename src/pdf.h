/* pdf.h - PDF text extraction (no external libraries) */
#ifndef TC_PDF_H
#define TC_PDF_H

#include <stddef.h>
#include "buf.h"

/* Extract the text of pages first_page..last_page (1-based, 0 = from the first / to the
   last page) as UTF-8. Each page starts with a "--- page N ---" line. Returns the total
   number of pages in the document, or -1 with a message in err. A range past the end
   appends nothing and still returns the page count. */
int pdf_to_text(const char *data, size_t len, int first_page, int last_page, buf_t *out,
                char *err, size_t errlen);

/* Does the buffer look like a PDF ("%PDF-" near the start)? */
int pdf_is_pdf(const char *data, size_t len);

/* Parse a page range: "3", "2-5", "4-" (to the end, last = 0), "-3". 0 or -1. */
int pdf_parse_pages(const char *spec, int *first, int *last);

#endif
