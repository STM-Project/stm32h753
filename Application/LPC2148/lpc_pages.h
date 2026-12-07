#ifndef LPC_PAGES_H
#define LPC_PAGES_H
#include <stddef.h>

#define LPC_STREAM_BUFFER_SIZE ( 2u * 1024u )
#define LPC_PANEL_SD_PAGE 65535u

const char *LPC_StoragePageError ( void );
size_t LPC_StoragePageSize ( unsigned page );
size_t LPC_StorageReadPageChunk ( unsigned page, size_t expected, size_t offset, char *out, size_t length );
#endif
