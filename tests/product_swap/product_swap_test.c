/* Product-path disk swap with a direct sector check.
 *
 *    product_swap_test <core.so> <d1.cue> <d1.bin> <d2.cue> <d2.bin> \
 *       <d3.cue> <d3.bin> <missing.cue> <corrupt.cue> [<d1.chd> <d2.chd>]
 *
 * Loads a core built with -DOPERA_TEST_HOOKS (so opera_test_read_cd_sector()
 * and opera_test_get_cd_toc() are reachable), drives the real extended Disk
 * Control callbacks for every swap, and after each one reads a sector
 * through the emulated CD-ROM device and compares it with the bytes read
 * straight from that disc's .bin file.  The swap is the product's; only the
 * read is a test hook.  The discs differ in data and track layout, so old
 * media, an old TOC or an old read-ahead buffer always mismatches.
 *
 * The save and system directories come from OPERA_TEST_SYSTEM_DIR and
 * OPERA_TEST_SAVE_DIR; each run gets its own, so parallel runs cannot mix
 * their NVRAM files.
 *
 * Every check prints "ok [ID] text" or "FAIL [ID] text".  Exit codes:
 *    0  every check passed
 *    1  an assertion failed (the fault-injection run expects this one)
 *    2  bad command line
 *    3  environment or core could not be set up
 */
#include <dlfcn.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include <libretro.h>

#define LBA 100
#define SECTOR 2352
#define DATA_OFFSET 16

#define EXIT_ASSERT 1
#define EXIT_USAGE  2
#define EXIT_ENV    3

static struct retro_disk_control_ext_callback g_disk_cb;
static const struct retro_disk_control_ext_callback *g_disk;
static const char *g_system_dir;
static const char *g_save_dir;
static unsigned g_check_id;
static int g_pass;
static int g_fail;

static void *g_handle;
static int g_inited;
static int g_loaded;

static void (*g_unload)(void);
static void (*g_deinit)(void);

static int (*hook_read)(uint32_t, void *, uint32_t, uint32_t *);
static int (*hook_toc)(uint8_t *, uint8_t *, uint32_t *);

static void cleanup(void)
{
   if (g_loaded && g_unload)
   {
      g_unload();
      g_loaded = 0;
   }
   if (g_inited && g_deinit)
   {
      g_deinit();
      g_inited = 0;
   }
   if (g_handle)
   {
      dlclose(g_handle);
      g_handle = NULL;
   }
}

static void fatal(int code, const char *fmt, ...)
{
   va_list ap;

   printf("FATAL[%d]: ", code);
   va_start(ap, fmt);
   vprintf(fmt, ap);
   va_end(ap);
   printf("\n");
   cleanup();
   exit(code);
}

static void log_cb(enum retro_log_level level, const char *fmt, ...)
{
   va_list ap;
   (void)level;
   va_start(ap, fmt);
   vfprintf(stderr, fmt, ap);
   va_end(ap);
}

static bool env_cb(unsigned cmd, void *data)
{
   switch (cmd)
   {
      case RETRO_ENVIRONMENT_SET_PIXEL_FORMAT:
         return true;
      case RETRO_ENVIRONMENT_GET_SYSTEM_DIRECTORY:
         *(const char **)data = g_system_dir;
         return true;
      case RETRO_ENVIRONMENT_GET_SAVE_DIRECTORY:
         *(const char **)data = g_save_dir;
         return true;
      case RETRO_ENVIRONMENT_GET_LOG_INTERFACE:
         ((struct retro_log_callback *)data)->log = log_cb;
         return true;
      case RETRO_ENVIRONMENT_GET_LANGUAGE:
         *(unsigned *)data = RETRO_LANGUAGE_ENGLISH;
         return true;
      case RETRO_ENVIRONMENT_GET_VARIABLE:
         {
            struct retro_variable *var = (struct retro_variable *)data;
            if (var->key && strcmp(var->key, "opera_nvram_storage") == 0)
            {
               var->value = "per game";
               return true;
            }
            if (var->key && strcmp(var->key, "opera_nvram_version") == 0)
            {
               var->value = "0";
               return true;
            }
            return false;
         }
      case RETRO_ENVIRONMENT_GET_VARIABLE_UPDATE:
         *(bool *)data = false;
         return true;
      case RETRO_ENVIRONMENT_GET_CAN_DUPE:
         *(bool *)data = true;
         return true;
      case RETRO_ENVIRONMENT_GET_DISK_CONTROL_INTERFACE_VERSION:
         *(unsigned *)data = 1;
         return true;
      case RETRO_ENVIRONMENT_SET_DISK_CONTROL_EXT_INTERFACE:
         g_disk_cb = *(const struct retro_disk_control_ext_callback *)data;
         g_disk = &g_disk_cb;
         return true;
      case RETRO_ENVIRONMENT_SET_SUPPORT_NO_GAME:
      case RETRO_ENVIRONMENT_SET_CONTROLLER_INFO:
      case RETRO_ENVIRONMENT_SET_PERFORMANCE_LEVEL:
      case RETRO_ENVIRONMENT_SET_SERIALIZATION_QUIRKS:
      case RETRO_ENVIRONMENT_SET_INPUT_DESCRIPTORS:
      case RETRO_ENVIRONMENT_SET_SYSTEM_AV_INFO:
      case RETRO_ENVIRONMENT_SET_GEOMETRY:
         return true;
      default:
         return false;
   }
}

static int check(int ok, const char *what)
{
   g_check_id++;
   printf("%s [%03u] %s\n", ok ? "ok" : "FAIL", g_check_id, what);
   if (ok)
      g_pass++;
   else
      g_fail++;
   return ok;
}

/* A check whose failure makes everything after it unsafe: it stops the
 * test as an assertion failure, not as an environment error. */
static void step(int ok, const char *what)
{
   if (!check(ok, what))
   {
      printf("FATAL: a required step failed, stopping\n");
      cleanup();
      exit(EXIT_ASSERT);
   }
}

/* The data sector as it sits in the .bin, read without the emulator. */
static int raw_expected(const char *bin, uint32_t lba, uint8_t *out, uint32_t len)
{
   FILE *f = fopen(bin, "rb");
   size_t got;

   if (!f)
      return 0;
   if (fseek(f, (long)lba * SECTOR + DATA_OFFSET, SEEK_SET) != 0)
   {
      fclose(f);
      return 0;
   }
   got = fread(out, 1, len, f);
   fclose(f);
   return got == len;
}

/* Track 2's start MSF, read from the CUE text. */
static uint32_t cue_track2_msf(const char *cue)
{
   FILE *f = fopen(cue, "r");
   char line[1024];
   int in_track2 = 0;
   uint32_t msf = 0;

   if (!f)
      return 0;
   while (fgets(line, sizeof(line), f))
   {
      unsigned m, s, fr;
      char *p = line;
      while (*p == ' ' || *p == '\t')
         p++;
      if (strncmp(p, "TRACK 02", 8) == 0)
         in_track2 = 1;
      else if (in_track2 && strncmp(p, "INDEX 01", 8) == 0
            && sscanf(p, "INDEX 01 %u:%u:%u", &m, &s, &fr) == 3)
      {
         /* The TOC entry is the track's LBA with the 150-sector lead-in
          * bias, as the drive reports it. */
         uint32_t lba = m * 4500 + s * 75 + fr + 150;
         msf = ((lba / 4500) << 16) | (((lba / 75) % 60) << 8) | (lba % 75);
         break;
      }
   }
   fclose(f);
   return msf;
}

static int read_matches(const char *bin, const char *what)
{
   uint8_t got[4096];
   uint8_t want[4096];
   uint32_t len = 0;
   int rv = hook_read(LBA, got, sizeof(got), &len);

   if (rv != 0)
      return check(0, what);
   if (len == 0 || len > sizeof(got) || !raw_expected(bin, LBA, want, len))
      return check(0, what);
   return check(memcmp(got, want, len) == 0, what);
}

static int file_readable(const char *path)
{
   FILE *f = fopen(path, "rb");
   if (!f)
      return 0;
   fclose(f);
   return 1;
}

int main(int argc, char **argv)
{
   void (*set_environment)(retro_environment_t);
   void (*init)(void);
   bool (*load_game)(const struct retro_game_info *);
   struct retro_game_info info;
   uint8_t first = 0, last = 0;
   uint32_t track2 = 0;
   struct stat st;
   const char *env;

   setvbuf(stdout, NULL, _IONBF, 0);

   /* Exactly: core + 8 fixtures, optionally + 2 CHD images. */
   if (argc != 10 && argc != 12)
   {
      fprintf(stderr, "usage: %s <core.so> <d1.cue> <d1.bin> <d2.cue> <d2.bin> "
            "<d3.cue> <d3.bin> <missing.cue> <corrupt.cue> [<d1.chd> <d2.chd>]\n",
            argv[0]);
      return EXIT_USAGE;
   }

   env = getenv("OPERA_TEST_SYSTEM_DIR");
   if (!env || !*env || stat(env, &st) != 0 || !S_ISDIR(st.st_mode))
      fatal(EXIT_ENV, "OPERA_TEST_SYSTEM_DIR is not a directory");
   g_system_dir = env;
   env = getenv("OPERA_TEST_SAVE_DIR");
   if (!env || !*env || stat(env, &st) != 0 || !S_ISDIR(st.st_mode))
      fatal(EXIT_ENV, "OPERA_TEST_SAVE_DIR is not a directory");
   g_save_dir = env;

   g_handle = dlopen(argv[1], RTLD_NOW | RTLD_LOCAL);
   if (!g_handle)
      fatal(EXIT_ENV, "dlopen %s: %s", argv[1], dlerror());
   set_environment = (void (*)(retro_environment_t))
      dlsym(g_handle, "retro_set_environment");
   init = (void (*)(void))dlsym(g_handle, "retro_init");
   g_deinit = (void (*)(void))dlsym(g_handle, "retro_deinit");
   load_game = (bool (*)(const struct retro_game_info *))
      dlsym(g_handle, "retro_load_game");
   g_unload = (void (*)(void))dlsym(g_handle, "retro_unload_game");
   hook_read = (int (*)(uint32_t, void *, uint32_t, uint32_t *))
      dlsym(g_handle, "opera_test_read_cd_sector");
   hook_toc = (int (*)(uint8_t *, uint8_t *, uint32_t *))
      dlsym(g_handle, "opera_test_get_cd_toc");
   if (!set_environment || !init || !g_deinit || !load_game || !g_unload)
      fatal(EXIT_ENV, "the core lacks a libretro entry point");
   if (!hook_read || !hook_toc)
      fatal(EXIT_ENV, "the core lacks the test hooks");

   if (!file_readable(argv[2]) || !file_readable(argv[3])
       || !file_readable(argv[4]) || !file_readable(argv[5])
       || !file_readable(argv[6]) || !file_readable(argv[7])
       || !file_readable(argv[9]))
      fatal(EXIT_ENV, "a fixture is missing");
   if (argc == 12 && (!file_readable(argv[10]) || !file_readable(argv[11])))
      fatal(EXIT_ENV, "a CHD fixture is missing");

   set_environment(env_cb);
   init();
   g_inited = 1;

   memset(&info, 0, sizeof(info));
   info.path = argv[2];
   if (!load_game(&info))
      fatal(EXIT_ENV, "the core refused disc 1");
   g_loaded = 1;

   if (!g_disk)
      fatal(EXIT_ENV, "the core registered no disk control interface");
   if (!g_disk->set_eject_state || !g_disk->get_eject_state
       || !g_disk->get_image_index || !g_disk->set_image_index
       || !g_disk->get_num_images || !g_disk->replace_image_index
       || !g_disk->add_image_index)
      fatal(EXIT_ENV, "the disk control interface is incomplete");

   read_matches(argv[3], "product: disc 1 reads");

   /* A test-only rendezvous for the kill control: say the run is alive and
    * where it is, then wait to be killed (bounded, so it cannot hang). */
   if (getenv("OPERA_TEST_PAUSE_AFTER_FIRST") != NULL)
   {
      printf("READY\n");
      alarm(60);
      pause();
   }

   /* same disc, ejected and reinserted */
   step(g_disk->set_eject_state(true), "product: eject");
   step(g_disk->set_eject_state(false), "product: insert the same disc");
   read_matches(argv[3], "product: same disc reads again");

   /* disc 2, with a different layout */
   step(g_disk->set_eject_state(true), "product: eject for disc 2");
   step(g_disk->add_image_index(), "product: append disc 2");
   info.path = argv[4];
   step(g_disk->replace_image_index(1, &info), "product: slot 1 is disc 2");
   step(g_disk->set_image_index(1), "product: select disc 2");
   step(g_disk->set_eject_state(false), "product: insert disc 2");
   read_matches(argv[5], "product: disc 2 reads");
   step(hook_toc(&first, &last, &track2) == 0, "product: TOC readable");
   check(track2 == cue_track2_msf(argv[4]), "product: the drive TOC is disc 2's");

   /* disc 1 -> disc 2 -> disc 1 */
   step(g_disk->set_eject_state(true), "product: eject for the round trip");
   step(g_disk->set_image_index(0), "product: select disc 1 again");
   step(g_disk->set_eject_state(false), "product: insert disc 1 again");
   read_matches(argv[3], "product: disc 1 reads after the round trip");

   /* a third disc */
   step(g_disk->set_eject_state(true), "product: eject for disc 3");
   step(g_disk->add_image_index(), "product: append disc 3");
   info.path = argv[6];
   step(g_disk->replace_image_index(2, &info), "product: slot 2 is disc 3");
   step(g_disk->set_image_index(2), "product: select disc 3");
   step(g_disk->set_eject_state(false), "product: insert disc 3");
   read_matches(argv[7], "product: disc 3 reads");

   /* a missing image fails, the old media stays usable */
   step(g_disk->set_eject_state(true), "product: eject for a missing disc");
   step(g_disk->add_image_index(), "product: append a slot");
   info.path = argv[8];
   step(g_disk->replace_image_index(3, &info), "product: slot 3 is missing");
   step(g_disk->set_image_index(3), "product: select the missing disc");
   check(!g_disk->set_eject_state(false), "product: inserting the missing disc fails");
   check(g_disk->get_eject_state(), "product: the tray stays open");
   /* The tray is open but the media change is deferred: the running
    * game keeps its disc until an insert is confirmed. */
   read_matches(argv[7], "product: the open tray still reads disc 3");
   step(g_disk->set_image_index(2), "product: select disc 3 again");
   step(g_disk->set_eject_state(false), "product: put disc 3 back");
   read_matches(argv[7], "product: disc 3 reads again");

   /* a corrupt image fails too */
   info.path = argv[9];
   step(g_disk->set_eject_state(true), "product: eject for the corrupt disc");
   step(g_disk->replace_image_index(3, &info), "product: slot 3 is corrupt");
   step(g_disk->set_image_index(3), "product: select the corrupt disc");
   check(!g_disk->set_eject_state(false), "product: inserting the corrupt disc fails");
   step(g_disk->set_image_index(2), "product: select disc 3 once more");
   step(g_disk->set_eject_state(false), "product: put disc 3 back again");
   read_matches(argv[7], "product: disc 3 reads after that");

   /* retry with a good disc */
   step(g_disk->set_eject_state(true), "product: eject for the retry");
   step(g_disk->set_image_index(0), "product: retry with disc 1");
   step(g_disk->set_eject_state(false), "product: insert disc 1");
   read_matches(argv[3], "product: disc 1 reads after the retry");

   /* no disc selected: the tray closes empty and reads fail */
   step(g_disk->set_eject_state(true), "product: eject for no disc");
   step(g_disk->set_image_index(g_disk->get_num_images()),
         "product: select no disc");
   step(g_disk->set_eject_state(false), "product: close the tray empty");
   {
      uint8_t got[4096];
      uint32_t len = 0;
      check(hook_read(LBA, got, sizeof(got), &len) != 0,
            "product: an empty drive serves no sector");
   }
   step(g_disk->set_eject_state(true), "product: eject the empty tray");
   step(g_disk->set_image_index(0), "product: put disc 1 back");
   step(g_disk->set_eject_state(false), "product: insert disc 1 again");
   read_matches(argv[3], "product: disc 1 reads again");

   /* CHD through the same product path */
   if (argc == 12)
   {
      step(g_disk->set_eject_state(true), "product: eject for CHD");
      step(g_disk->add_image_index(), "product: append CHD");
      info.path = argv[10];
      step(g_disk->replace_image_index(4, &info), "product: slot 4 is disc 1 CHD");
      step(g_disk->set_image_index(4), "product: select CHD");
      step(g_disk->set_eject_state(false), "product: insert CHD");
      read_matches(argv[3], "product: the CHD returns disc 1's bytes");

      step(g_disk->set_eject_state(true), "product: eject for disc 2 CHD");
      step(g_disk->add_image_index(), "product: append disc 2 CHD");
      info.path = argv[11];
      step(g_disk->replace_image_index(5, &info), "product: slot 5 is disc 2 CHD");
      step(g_disk->set_image_index(5), "product: select disc 2 CHD");
      step(g_disk->set_eject_state(false), "product: insert disc 2 CHD");
      read_matches(argv[5], "product: the CHD returns disc 2's bytes");

      step(g_disk->set_eject_state(true), "product: eject after CHD");
      step(g_disk->set_image_index(0), "product: CHD -> CUE back to disc 1");
      step(g_disk->set_eject_state(false), "product: insert disc 1 after CHD");
      read_matches(argv[3], "product: disc 1 reads after CHD");
   }

   /* Removing every image and closing the tray empties the drive. */
   step(g_disk->set_eject_state(true), "removal: eject");
   while (g_disk->get_num_images() > 0)
      check(g_disk->replace_image_index(g_disk->get_num_images() - 1, NULL),
            "removal: remove an image");
   check(g_disk->get_num_images() == 0, "removal: no images left");
   step(g_disk->set_eject_state(false), "removal: close the empty tray");
   {
      uint8_t got[4096];
      uint32_t len = 0;
      check(hook_read(LBA, got, sizeof(got), &len) != 0,
            "removal: the drive is empty");
   }

   cleanup();

   printf("\n%s (%d passed, %d failed)\n", g_fail ? "FAIL" : "PASS",
         g_pass, g_fail);
   return g_fail ? EXIT_ASSERT : 0;
}
