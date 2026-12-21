/* CD-ROM media swap check: what the drive reads after a swap.
 *
 *    cdrom_media_test <disc1.cue> <disc2.cue> [<disc1.chd> <disc2.chd>]
 *
 * Drives the real 3DO CD-ROM device (opera_cdrom) through the same
 * cdimage callbacks the libretro core installs, reads a data sector with
 * a READ_DATA command, and compares what the drive returns with what the
 * image on disc holds.  The two discs are made with different salts and
 * track layouts, so a drive that kept the old media, TOC or read-ahead
 * would return the other disc's bytes and fail.  Every pair of formats
 * (CUE/BIN and CHD) is swapped in both directions, and a failed open has
 * to leave the old media readable.
 */
#include <stdio.h>
#include <string.h>
#include <stdint.h>
#include <stdlib.h>

#include "retro_cdimage.h"
#include "libopera/opera_cdrom.h"
#include "libopera/opera_clock.h"

static cdimage_t IMG;
static cdrom_device_t CD;
static uint32_t CUR_SECTOR;
static int FAILS;

static void check(int ok, const char *what)
{
   if (ok)
      printf("ok   %s\n", what);
   else
   {
      printf("FAIL %s\n", what);
      FAILS++;
   }
}

static uint32_t cb_size(void)
{
   return (uint32_t)retro_cdimage_get_number_of_logical_blocks(&IMG);
}

static void cb_set(uint32_t sector)
{
   CUR_SECTOR = sector;
}

static void cb_read(void *buf, size_t len)
{
   retro_cdimage_read_sector(&IMG, CUR_SECTOR, buf, len);
}

static void cb_toc(uint8_t *first, uint8_t *last, uint8_t *disc_id,
                   void *toc, uint32_t size)
{
   retro_cdimage_get_toc(&IMG, first, last, disc_id, toc, size);
}

static int swap_media(const char *path)
{
   cdimage_t next;

   memset(&next, 0, sizeof(next));
   if (retro_cdimage_open(path, &next) == -1)
      return -1;

   retro_cdimage_close(&IMG);
   IMG = next;
   opera_cdrom_media_load(&CD);
   return 0;
}

/* Reads one sector through the emulated drive's READ_DATA command. */
static int drive_read(uint32_t lba, uint8_t *out, uint32_t *len)
{
   uint32_t lba150 = lba + 150;
   unsigned i;

   opera_cdrom_send_cmd(&CD, CDROM_CMD_READ_DATA);
   opera_cdrom_send_cmd(&CD, (uint8_t)(lba150 / 4500));
   opera_cdrom_send_cmd(&CD, (uint8_t)((lba150 / 75) % 60));
   opera_cdrom_send_cmd(&CD, (uint8_t)(lba150 % 75));
   opera_cdrom_send_cmd(&CD, 0);
   opera_cdrom_send_cmd(&CD, 0);
   opera_cdrom_send_cmd(&CD, 1);   /* one block */

   for (i = 0; i < 200000 && CD.data_len == 0; i++)
   {
      opera_clock_push_cycles(1000);
      opera_cdrom_update_fiq(&CD);
   }
   if (CD.data_len == 0)
   {
      fprintf(stderr, "drive_read(%u): xbus=%02x poll=%02x blocks=%u\n",
            lba, CD.xbus_status, CD.poll, CD.blocks_requested);
      return -1;
   }

   *len = (CD.data_len < CD.read_sector_size)
      ? CD.data_len : CD.read_sector_size;
   memcpy(out, CD.data, *len);
   while (CD.data_len)
      opera_cdrom_fifo_get_data(&CD);
   return 0;
}

static void expected(uint32_t lba, uint8_t *out, uint32_t len)
{
   retro_cdimage_read_sector(&IMG, lba, out, len);
}

static uint32_t track2_msf(const cdrom_device_t *cd)
{
   if (cd->disc.track_last < 2)
      return 0;
   return ((uint32_t)cd->disc.disc_toc[2].minutes << 16)
        | ((uint32_t)cd->disc.disc_toc[2].seconds << 8)
        |  (uint32_t)cd->disc.disc_toc[2].frames;
}

/* The same track start, read from the image the drive was given. */
static uint32_t image_track2_msf(void)
{
   uint8_t first = 0, last = 0, disc_id = 0;
   toc_entry_t toc[100];

   memset(toc, 0, sizeof(toc));
   retro_cdimage_get_toc(&IMG, &first, &last, &disc_id, toc, sizeof(toc));
   return ((uint32_t)toc[2].minutes << 16)
        | ((uint32_t)toc[2].seconds << 8)
        |  (uint32_t)toc[2].frames;
}

#define LBA 100
static uint8_t FIRST[4096];
static uint32_t FIRST_LEN;

int main(int argc, char **argv)
{
   uint8_t data[4096];
   uint8_t want[4096];
   uint32_t len;
   uint32_t disc1_track2;
   uint8_t track1_last;

   if (argc < 3)
   {
      fprintf(stderr, "usage: %s <disc1.cue> <disc2.cue> [<disc1.chd> <disc2.chd>]\n",
            argv[0]);
      return 2;
   }

   setvbuf(stdout, NULL, _IONBF, 0);
   opera_clock_reset();
   opera_cdrom_set_callbacks(cb_size, cb_set, cb_read, cb_toc);
   opera_cdrom_init(&CD);

   /* ---- disc 1 in the drive ---- */
   check(swap_media(argv[1]) == 0, "disc 1 opens");
   check(drive_read(LBA, FIRST, &FIRST_LEN) == 0, "disc 1 sector reads");
   expected(LBA, want, FIRST_LEN);
   check(memcmp(FIRST, want, FIRST_LEN) == 0,
         "the drive returns disc 1's bytes");
   track1_last  = CD.disc.track_last;
   disc1_track2 = track2_msf(&CD);

   /* ---- swap to disc 2 ---- */
   check(swap_media(argv[2]) == 0, "disc 2 opens");
   check(drive_read(LBA, data, &len) == 0, "disc 2 sector reads");
   expected(LBA, want, len);
   check(len == FIRST_LEN, "the sector size is unchanged");
   check(memcmp(data, want, len) == 0,
         "the drive returns disc 2's bytes");
   check((len != FIRST_LEN) || (memcmp(data, FIRST, len) != 0),
         "disc 2's bytes differ from disc 1's (not stale media)");
   check(CD.disc.track_last == track1_last,
         "the track count is still the disc's");
   check(track2_msf(&CD) == image_track2_msf(),
         "the drive's TOC matches the image in it");
   check(track2_msf(&CD) != disc1_track2,
         "the track 2 start LBA changed with disc 2");

   /* ---- and back ---- */
   check(swap_media(argv[1]) == 0, "disc 1 reopens");
   check(drive_read(LBA, data, &len) == 0, "disc 1 sector reads again");
   check((len == FIRST_LEN) && (memcmp(data, FIRST, len) == 0),
         "the drive returns disc 1's bytes again");

   /* ---- same disc, ejected and reinserted ---- */
   opera_cdrom_media_eject(&CD);
   opera_cdrom_media_load(&CD);
   check(drive_read(LBA, data, &len) == 0, "same disc reads after reinsert");
   check((len == FIRST_LEN) && (memcmp(data, FIRST, len) == 0),
         "the same disc's bytes are back");

   /* ---- a failed open leaves the old media alone ---- */
   check(swap_media("/no-such-file.cue") == -1, "a missing image fails to open");
   check(drive_read(LBA, data, &len) == 0, "the old media still reads");
   check((len == FIRST_LEN) && (memcmp(data, FIRST, len) == 0),
         "the old media's bytes are unchanged");

   /* ---- CHD ---- */
   if (argc >= 5)
   {
      check(swap_media(argv[3]) == 0, "disc 1 CHD opens");
      check(drive_read(LBA, data, &len) == 0, "disc 1 CHD sector reads");
      check((len == FIRST_LEN) && (memcmp(data, FIRST, len) == 0),
            "the CHD returns the same disc 1 bytes");

      check(swap_media(argv[4]) == 0, "disc 2 CHD opens (CHD -> CHD)");
      check(drive_read(LBA, data, &len) == 0, "disc 2 CHD sector reads");
      expected(LBA, want, len);
      check(memcmp(data, want, len) == 0,
            "the drive returns disc 2 CHD's bytes");
      check((len != FIRST_LEN) || (memcmp(data, FIRST, len) != 0),
            "disc 2 CHD's bytes differ from disc 1's");

      check(swap_media(argv[1]) == 0, "disc 1 CUE opens (CHD -> CUE)");
      check(drive_read(LBA, data, &len) == 0, "disc 1 CUE sector reads");
      check((len == FIRST_LEN) && (memcmp(data, FIRST, len) == 0),
            "the CUE returns the same disc 1 bytes");

      check(swap_media(argv[4]) == 0, "disc 2 CHD opens (CUE -> CHD)");
      check(drive_read(LBA, data, &len) == 0, "disc 2 CHD sector reads again");
      expected(LBA, want, len);
      check(memcmp(data, want, len) == 0,
            "the drive returns disc 2 CHD's bytes again");
   }

   retro_cdimage_close(&IMG);
   printf("\n%s (%d failed)\n", FAILS ? "FAIL" : "PASS", FAILS);
   return FAILS ? 1 : 0;
}
