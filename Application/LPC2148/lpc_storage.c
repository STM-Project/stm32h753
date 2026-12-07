#include "lpc_pages.h"
#include "timer.h"
#include "ff.h"
#include <stdio.h>
#include <string.h>
static FIL file __attribute__ ( ( aligned ( 32 ) ) );
/* DMA reads use internal, cache-line-aligned staging memory. Copy completed
 * chunks to the queued SDRAM response; never issue a whole-page DMA transfer. */
static unsigned char pageReadBuffer[4096] __attribute__ ( ( aligned ( 32 ) ) );
static char pageError[128];
const char *LPC_StoragePageError ( void )
{
	return pageError;
}
static const char page_path[] = "0:/LPC/NOWA.HTM";

/* Open only while inspecting/reading SD; no FIL or SD mutex survives a packet.
 * This also makes cancellation, timeout and channel reuse resource-free. */
size_t LPC_StoragePageSize ( unsigned page )
{
	pageError[0] = 0;
	if ( page != LPC_PANEL_SD_PAGE )
		return 0;
	if ( !TakeMutex ( Semphr_cardSD, 1000 ) )
	{
		snprintf ( pageError, sizeof pageError, "SD zajeta." );
		return 0;
	}
	size_t size = 0;
	FRESULT result = f_open ( &file, page_path, FA_READ );
	if ( result == FR_OK )
	{
		size = f_size ( &file );
		result = f_close ( &file );
		if ( result != FR_OK )
			size = 0;
	}
	if ( !size )
		snprintf ( pageError, sizeof pageError, "Nie odczytano rozmiaru %s (FatFs=%u).", page_path, (unsigned) result );
	GiveMutex ( Semphr_cardSD );
	return size;
}

size_t LPC_StorageReadPageChunk ( unsigned page, size_t expected, size_t offset, char *out, size_t length )
{
	if ( page != LPC_PANEL_SD_PAGE || !out || !length || length > sizeof pageReadBuffer || offset > expected || length > expected - offset )
		return 0;
	if ( !TakeMutex ( Semphr_cardSD, 1000 ) )
		return 0;
	size_t copied = 0;
	FRESULT result = f_open ( &file, page_path, FA_READ );
	if ( result == FR_OK )
	{
		if ( f_size ( &file ) != expected )
			result = FR_INVALID_OBJECT;
		while ( result == FR_OK && copied < length )
		{
			/* FatFs copies a partial first sector with the CPU. A subsequent
			 * direct DMA read at a 4-byte-but-not-32-byte-aligned destination
			 * invalidates dirty prefix bytes in the same cache line. Avoid
			 * that mixed path: seek/read whole sectors into aligned staging.
			 * Only the final EOF sector can be partial; no DMA follows it. */
			size_t position = offset + copied;
			size_t aligned = position & ~(size_t) 511U;
			size_t skip = position - aligned;
			size_t take = length - copied;
			if ( take > sizeof pageReadBuffer - skip )
				take = sizeof pageReadBuffer - skip;
			size_t read_size = ( skip + take + 511U ) & ~(size_t) 511U;
			if ( read_size > expected - aligned )
				read_size = expected - aligned;
			UINT got = 0;
			result = f_lseek ( &file, aligned );
			if ( result == FR_OK )
				result = f_read ( &file, pageReadBuffer, (UINT) read_size, &got );
			if ( result != FR_OK || got != read_size )
				break;
			memcpy ( out + copied, pageReadBuffer + skip, take );
			copied += take;
		}
		FRESULT closed = f_close ( &file );
		if ( result == FR_OK )
			result = closed;
	}
	if ( result != FR_OK || copied != length )
	{
		copied = 0;
		snprintf ( pageError, sizeof pageError, "Blad strumienia %s po %u bajtach (FatFs=%u).", page_path, (unsigned) offset, (unsigned) result );
	}
	GiveMutex ( Semphr_cardSD );
	return copied;
}
