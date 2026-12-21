/* Disk control through the core's libretro entry points.
 *
 *    disk_control_test <core.so> <disc1.cue> <disc2.cue> <game.iso> <missing.cue>
 *
 * Loads the core the way a frontend does (dlopen, retro_set_environment,
 * retro_init, retro_load_game), captures the extended disk control
 * interface the core registers, and drives it: the image list, the tray
 * state, a stateful swap to a second disc, a swap back, and a failed swap
 * that must leave the tray open and the old media usable.  A raw ISO is
 * loaded as well, so the CUE/BIN and ISO paths are both exercised.
 *
 * The core is the real shared object, built by the Makefile; the harness
 * itself is built with AddressSanitizer + UBSan by tests/libretro/run.
 */
#include <dlfcn.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <libretro.h>

static struct retro_disk_control_ext_callback g_disk_cb;
static const struct retro_disk_control_ext_callback *g_disk;
static const char *g_system_dir;
static const char *g_save_dir;
static int g_shutdown;

static char g_log[64 * 1024];
static size_t g_log_used;
static int g_pass;
static int g_fail;

static void log_cb(enum retro_log_level level, const char *fmt, ...)
{
   va_list ap;
   int n;

   (void)level;
   if (g_log_used + 1 >= sizeof(g_log))
      return;

   va_start(ap, fmt);
   n = vsnprintf(g_log + g_log_used, sizeof(g_log) - g_log_used, fmt, ap);
   va_end(ap);
   if (n > 0)
      g_log_used += (size_t)n;
   if (g_log_used >= sizeof(g_log))
      g_log_used = sizeof(g_log) - 1;
   g_log[g_log_used] = 0;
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
         /* The core hands over a stack copy that dies with
          * retro_load_game(): keep our own. */
         g_disk_cb = *(const struct retro_disk_control_ext_callback *)data;
         g_disk    = &g_disk_cb;
         return true;
      case RETRO_ENVIRONMENT_SET_SUPPORT_NO_GAME:
      case RETRO_ENVIRONMENT_SET_CONTROLLER_INFO:
      case RETRO_ENVIRONMENT_SET_PERFORMANCE_LEVEL:
      case RETRO_ENVIRONMENT_SET_SERIALIZATION_QUIRKS:
      case RETRO_ENVIRONMENT_SET_INPUT_DESCRIPTORS:
      case RETRO_ENVIRONMENT_SET_SYSTEM_AV_INFO:
      case RETRO_ENVIRONMENT_SET_GEOMETRY:
         return true;
      case RETRO_ENVIRONMENT_SHUTDOWN:
         g_shutdown = 1;
         return true;
      default:
         return false;
   }
}

static void check(int ok, const char *what)
{
   if (ok)
   {
      g_pass++;
      printf("PASS: %s\n", what);
   }
   else
   {
      g_fail++;
      printf("FAIL: %s\n", what);
   }
}

static void log_clear(void)
{
   g_log_used = 0;
   g_log[0]   = 0;
}

static int log_count(const char *needle)
{
   int count = 0;
   const char *p = g_log;

   while ((p = strstr(p, needle)) != NULL)
   {
      count++;
      p += strlen(needle);
   }
   return count;
}

static int path_is(unsigned index, const char *expected)
{
   char path[4096];

   path[0] = 0;
   if (!g_disk->get_image_path(index, path, sizeof(path)))
      return 0;
   return strcmp(path, expected) == 0;
}

struct core
{
   void *handle;
   void (*set_environment)(retro_environment_t);
   void (*init)(void);
   void (*deinit)(void);
   bool (*load_game)(const struct retro_game_info *);
   void  (*unload_game)(void);
};

static int core_open(struct core *core, const char *path)
{
   memset(core, 0, sizeof(*core));
   core->handle = dlopen(path, RTLD_NOW | RTLD_LOCAL);
   if (!core->handle)
   {
      printf("FAIL: dlopen %s: %s\n", path, dlerror());
      return 0;
   }
   core->set_environment = (void (*)(retro_environment_t))
      dlsym(core->handle, "retro_set_environment");
   core->init = (void (*)(void))dlsym(core->handle, "retro_init");
   core->deinit = (void (*)(void))dlsym(core->handle, "retro_deinit");
   core->load_game = (bool (*)(const struct retro_game_info *))
      dlsym(core->handle, "retro_load_game");
   core->unload_game = (void (*)(void))dlsym(core->handle, "retro_unload_game");
   return core->set_environment && core->init && core->deinit
      && core->load_game && core->unload_game;
}

static int load(struct core *core, const char *path)
{
   struct retro_game_info info;

   memset(&info, 0, sizeof(info));
   info.path = path;
   g_disk    = NULL;
   return core->load_game(&info) ? 1 : 0;
}

int main(int argc, char **argv)
{
   struct core core;
   struct retro_game_info info;

   if (argc < 6)
   {
      fprintf(stderr, "usage: %s <core.so> <disc1.cue> <disc2.cue> <game.iso> <missing.cue>\n",
            argv[0]);
      return 2;
   }

   g_system_dir = "/tmp";
   g_save_dir   = "/tmp";

   if (!core_open(&core, argv[1]))
      return 1;

   core.set_environment(env_cb);
   core.init();

   /* ---- one disc, then a second appended ---- */
   check(load(&core, argv[2]), "load disc 1 (CUE/BIN)");
   check(g_disk != NULL, "core registered the extended disk interface");
   check(g_disk->get_num_images() == 1, "one image after load");
   check(path_is(0, argv[2]), "image 0 is disc 1");
   check(g_disk->get_image_index() == 0, "index starts at 0");
   check(!g_disk->get_eject_state(), "tray starts closed");

   check(g_disk->add_image_index(), "append an image slot");
   check(g_disk->get_num_images() == 2, "two images after append");
   memset(&info, 0, sizeof(info));
   info.path = argv[3];
   check(g_disk->replace_image_index(1, &info), "fill slot 1 with disc 2");
   check(path_is(1, argv[3]), "image 1 is disc 2");
   check(g_disk->set_image_index(1), "select image 1");
   check(g_disk->get_image_index() == 1, "index is 1");
   check(!g_disk->set_image_index(2), "an index past the list is refused");
   check(g_disk->get_image_index() == 1, "refused index left the index alone");

   /* ---- tray open/close swaps the media ---- */
   log_clear();
   check(g_disk->set_eject_state(true), "eject");
   check(g_disk->get_eject_state(), "tray is open");
   check(g_disk->set_eject_state(false), "insert disc 2");
   check(!g_disk->get_eject_state(), "tray is closed");
   check(log_count("stateful swapped image") == 1, "one swap for disc 2");
   check(log_count("disc2.cue") >= 1, "the swap opened disc 2");

   /* ---- inserting the same index again does not re-swap ---- */
   check(g_disk->set_eject_state(true), "eject again");
   check(g_disk->set_eject_state(false), "insert the same disc");
   check(log_count("stateful swapped image") == 1, "same disc not swapped twice");

   /* ---- and back to disc 1 ---- */
   check(g_disk->set_eject_state(true), "eject for disc 1");
   check(g_disk->set_image_index(0), "select image 0");
   check(g_disk->set_eject_state(false), "insert disc 1");
   check(log_count("stateful swapped image") == 2, "a second swap happened");
   check(log_count("disc1.cue") >= 1, "the swap opened disc 1");

   /* ---- a bad image fails, leaves the tray open, media still usable ---- */
   check(g_disk->add_image_index(), "append a bad image slot");
   info.path = argv[5];
   check(g_disk->replace_image_index(2, &info), "fill slot 2 with a bad path");
   check(g_disk->set_eject_state(true), "eject before the bad insert");
   check(g_disk->set_image_index(2), "select the bad image");
   check(!g_disk->set_eject_state(false), "inserting the bad image fails");
   check(g_disk->get_eject_state(), "the tray stays open on failure");
   check(log_count("stateful swap failed") == 1, "the failure was logged");
   check(g_disk->set_image_index(1), "select disc 2 again");
   check(g_disk->set_eject_state(false), "insert disc 2 after the failure");
   check(log_count("stateful swapped image") == 3, "the swap works after failure");

   core.unload_game();

   /* ---- a raw ISO loads too ---- */
   check(load(&core, argv[4]), "load a raw ISO");
   check(g_disk != NULL && g_disk->get_num_images() == 1, "ISO: one image");
   check(path_is(0, argv[4]), "ISO: image 0 is the ISO");
   core.unload_game();

   check(!g_shutdown, "the core did not ask to shut down");

   core.deinit();
   dlclose(core.handle);

   printf("\n%d passed, %d failed\n", g_pass, g_fail);
   return g_fail ? 1 : 0;
}
