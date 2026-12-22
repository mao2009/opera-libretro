/* Disk control through the core's libretro entry points.
 *
 *    disk_control_test <core.so> <disc1.cue> <disc2.cue> <disc3.cue> \
 *       <game.iso> <missing.cue> <corrupt.cue> [<disc1.chd> <disc2.chd>]
 *
 * Loads the core the way a frontend does (dlopen, retro_set_environment,
 * retro_init, retro_load_game), captures the extended disk control
 * interface the core registers, and drives it.  Besides the image list and
 * the tray state it runs frames, so a swap happens while the 3DO is reading
 * the disc, and it compares the core's serialized state (CPU, RAM, NVRAM,
 * PRNG, video and sound state; the CD-ROM state is not serialized) before
 * and after a swap: everything but the media must be untouched.  A raw ISO
 * is loaded too, and CHDs when the runner passes them, so the CUE/BIN, ISO
 * and CHD paths are all exercised.
 *
 * The core is the real shared object, built by the Makefile; the harness
 * itself is built with AddressSanitizer + UBSan by tests/libretro/run.
 */
#include <dlfcn.h>
#include <dirent.h>
#include <limits.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <libretro.h>
#include <retro_miscellaneous.h>

#define DISK_MAX 16

static struct retro_disk_control_ext_callback g_disk_cb;
static const struct retro_disk_control_ext_callback *g_disk;
static const char *g_system_dir;
static const char *g_save_dir;
static int g_shutdown;

static char g_log[256 * 1024];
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
      case RETRO_ENVIRONMENT_GET_VARIABLE:
         {
            /* The NVRAM defaults RetroArch's core options give. */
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
         /* For the lifecycle test: a frontend that refuses the interface
          * leaves retro_load_game succeeding with no g_disk. */
         if (getenv("OPERA_TEST_REFUSE_DISK_INTERFACE") != NULL)
            return false;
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
   void (*set_video_refresh)(retro_video_refresh_t);
   void (*set_audio_sample)(retro_audio_sample_t);
   void (*set_audio_sample_batch)(retro_audio_sample_batch_t);
   void (*set_input_poll)(retro_input_poll_t);
   void (*set_input_state)(retro_input_state_t);
   void (*init)(void);
   void (*deinit)(void);
   void (*run)(void);
   bool (*load_game)(const struct retro_game_info *);
   void  (*unload_game)(void);
   size_t (*serialize_size)(void);
   bool (*serialize)(void *, size_t);
   bool (*unserialize)(const void *, size_t);
   void *(*get_memory_data)(unsigned);
   size_t (*get_memory_size)(unsigned);
};

static unsigned g_frames;

static void video_cb(const void *data, unsigned width, unsigned height,
                     size_t pitch)
{
   (void)data; (void)width; (void)height; (void)pitch;
   g_frames++;
}

static void audio_cb(int16_t left, int16_t right)
{
   (void)left; (void)right;
}

static size_t audio_batch_cb(const int16_t *data, size_t frames)
{
   (void)data;
   return frames;
}

static void input_poll_cb(void)
{
}

static int16_t input_state_cb(unsigned port, unsigned device, unsigned index,
                              unsigned id)
{
   (void)port; (void)device; (void)index; (void)id;
   return 0;
}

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
   core->set_video_refresh = (void (*)(retro_video_refresh_t))
      dlsym(core->handle, "retro_set_video_refresh");
   core->set_audio_sample = (void (*)(retro_audio_sample_t))
      dlsym(core->handle, "retro_set_audio_sample");
   core->set_audio_sample_batch = (void (*)(retro_audio_sample_batch_t))
      dlsym(core->handle, "retro_set_audio_sample_batch");
   core->set_input_poll = (void (*)(retro_input_poll_t))
      dlsym(core->handle, "retro_set_input_poll");
   core->set_input_state = (void (*)(retro_input_state_t))
      dlsym(core->handle, "retro_set_input_state");
   core->init = (void (*)(void))dlsym(core->handle, "retro_init");
   core->deinit = (void (*)(void))dlsym(core->handle, "retro_deinit");
   core->run = (void (*)(void))dlsym(core->handle, "retro_run");
   core->load_game = (bool (*)(const struct retro_game_info *))
      dlsym(core->handle, "retro_load_game");
   core->unload_game = (void (*)(void))dlsym(core->handle, "retro_unload_game");
   core->serialize_size = (size_t (*)(void))
      dlsym(core->handle, "retro_serialize_size");
   core->serialize = (bool (*)(void *, size_t))
      dlsym(core->handle, "retro_serialize");
   core->unserialize = (bool (*)(const void *, size_t))
      dlsym(core->handle, "retro_unserialize");
   core->get_memory_data = (void *(*)(unsigned))
      dlsym(core->handle, "retro_get_memory_data");
   core->get_memory_size = (size_t (*)(unsigned))
      dlsym(core->handle, "retro_get_memory_size");

   if (!(core->set_environment && core->set_video_refresh
         && core->set_audio_sample && core->set_audio_sample_batch
         && core->set_input_poll && core->set_input_state
         && core->init && core->deinit && core->run
         && core->load_game && core->unload_game
         && core->serialize_size && core->serialize && core->unserialize
         && core->get_memory_data && core->get_memory_size))
   {
      printf("FAIL: %s lacks a libretro entry point\n", path);
      dlclose(core->handle);
      core->handle = NULL;
      return 0;
   }
   return 1;
}

static int load(struct core *core, const char *path)
{
   struct retro_game_info info;

   memset(&info, 0, sizeof(info));
   info.path = path;
   return core->load_game(&info) ? 1 : 0;
}

static void run_frames(struct core *core, unsigned frames)
{
   unsigned i;
   for (i = 0; i < frames; i++)
      core->run();
}

/* Append image @path as the next disk and select it.  The API only lets
 * the image list change while the tray is ejected, so the tray is opened
 * first and left open: the caller closes it to load the media. */
static int append_and_select(const char *path)
{
   struct retro_game_info info;
   unsigned index;

   if (!g_disk->get_eject_state() && !g_disk->set_eject_state(true))
      return 0;
   if (!g_disk->add_image_index())
      return 0;
   index = g_disk->get_num_images() - 1;
   memset(&info, 0, sizeof(info));
   info.path = path;
   if (!g_disk->replace_image_index(index, &info))
      return 0;
   return g_disk->set_image_index(index);
}

/* Compare two states chunk by chunk.  Fills @diff with the names of the
 * chunks that differ (space separated) and returns whether ARM (the CPU)
 * and MEM2 (RAM and NVRAM) are identical. */
static int states_preserved(const unsigned char *a, const unsigned char *b,
                            size_t size, char *diff, size_t diff_len)
{
   size_t off_a = 0;
   size_t off_b = 0;
   int arm_same = 0;
   int mem_same = 0;

   diff[0] = 0;
   while (off_a + 8 <= size && off_b + 8 <= size)
   {
      char name_a[5];
      char name_b[5];
      uint32_t len_a;
      uint32_t len_b;

      memcpy(name_a, a + off_a, 4);
      name_a[4] = 0;
      memcpy(&len_a, a + off_a + 4, 4);
      memcpy(name_b, b + off_b, 4);
      name_b[4] = 0;
      memcpy(&len_b, b + off_b + 4, 4);

      if (strcmp(name_a, name_b) != 0 || len_a != len_b
          || off_a + 8 + len_a > size || off_b + 8 + len_b > size)
      {
         strncat(diff, "TRUNCATED", diff_len - strlen(diff) - 1);
         return 0;
      }
      if (memcmp(a + off_a + 8, b + off_b + 8, len_a) != 0)
      {
         if (strcmp(name_a, "ARM") == 0)
            arm_same = 0;
         if (strcmp(name_a, "MEM2") == 0)
            mem_same = 0;
         strncat(diff, name_a, diff_len - strlen(diff) - 1);
         strncat(diff, " ", diff_len - strlen(diff) - 1);
      }
      else
      {
         if (strcmp(name_a, "ARM") == 0)
            arm_same = 1;
         if (strcmp(name_a, "MEM2") == 0)
            mem_same = 1;
      }
      off_a += 8 + len_a;
      off_b += 8 + len_b;
   }
   return arm_same && mem_same;
}

static void state_test(struct core *core, const char *disc1, const char *disc2)
{
   size_t size;
   unsigned char *before;
   unsigned char *after;
   unsigned char *round;
   char diff[512];

   check(load(core, disc1), "state: load disc 1");
   run_frames(core, 90);

   size   = core->serialize_size();
   before = (unsigned char *)malloc(size);
   after  = (unsigned char *)malloc(size);
   round  = (unsigned char *)malloc(size);
   check(before && after && round && size > 0, "state: buffers");

   check(core->serialize(before, size), "state: serialize before the swap");

   check(g_disk->set_eject_state(true), "state: eject");
   check(append_and_select(disc2), "state: append and select disc 2");
   check(g_disk->set_eject_state(false), "state: insert disc 2");

   check(core->serialize(after, size), "state: serialize after the swap");
   check(states_preserved(before, after, size, diff, sizeof(diff)),
         "state: CPU (ARM) and RAM/NVRAM (MEM2) unchanged by the swap");
   check(diff[0] == 0 || strcmp(diff, "XBUS ") == 0,
         "state: only the CD-ROM (XBUS) chunk may differ");
   if (diff[0])
      printf("INFO: chunks that differ after the swap: %s\n", diff);
   else
      printf("INFO: every serialized chunk is identical after the swap\n");

   check(core->unserialize(before, size), "state: the pre-swap state loads");
   check(core->serialize(round, size), "state: re-serialize it");
   check(memcmp(before, round, size) == 0, "state: it round-trips byte for byte");

   free(before);
   free(after);
   free(round);
   core->unload_game();
}

static void write_text(const char *path, const char *text)
{
   FILE *f = fopen(path, "wb");
   if (f)
   {
      fwrite(text, 1, strlen(text), f);
      fclose(f);
   }
}

static void copy_file(const char *src, const char *dst)
{
   FILE *in = fopen(src, "rb");
   FILE *out = in ? fopen(dst, "wb") : NULL;
   char buf[4096];
   size_t n;

   if (!in || !out)
   {
      if (in)
         fclose(in);
      if (out)
         fclose(out);
      return;
   }
   while ((n = fread(buf, 1, sizeof(buf), in)) > 0)
      fwrite(buf, 1, n, out);
   fclose(in);
   fclose(out);
}

static void contract_test(struct core *core, const char *d1,
                          const char *d2, const char *d3)
{
   struct retro_game_info info;
   char path[4096];
   char label[128];
   unsigned i;

   check(load(core, d1), "contract: load");
   memset(&info, 0, sizeof(info));
   info.path = d2;
   check(!g_disk->set_image_index(1), "contract: set index refused while closed");
   check(!g_disk->replace_image_index(0, &info),
         "contract: replace refused while closed");

   check(g_disk->set_eject_state(true), "contract: eject");
   check(g_disk->add_image_index(), "contract: add slot 1");
   check(g_disk->replace_image_index(1, &info), "contract: fill slot 1");
   check(g_disk->add_image_index(), "contract: add slot 2");
   info.path = d3;
   check(g_disk->replace_image_index(2, &info), "contract: fill slot 2");
   check(g_disk->get_num_images() == 3, "contract: three images");
   check(g_disk->get_image_label(1, label, sizeof(label)),
         "contract: slot 1 has a label");
   check(strstr(label, "disc2") != NULL, "contract: the label is the disc's name");

   check(g_disk->set_image_index(1), "contract: select slot 1");
   check(g_disk->replace_image_index(1, NULL), "contract: remove slot 1");
   check(g_disk->get_num_images() == 2, "contract: two images after removal");
   check(g_disk->get_image_index() == 1, "contract: the index stays in range");
   check(path_is(1, d3), "contract: old slot 2 shifted to 1");
   check(!g_disk->get_image_path(2, path, sizeof(path)),
         "contract: the removed slot is gone");

   check(g_disk->replace_image_index(1, NULL), "contract: remove slot 1 again");
   check(g_disk->replace_image_index(0, NULL), "contract: remove slot 0");
   check(g_disk->get_num_images() == 0, "contract: no images left");
   check(g_disk->get_image_index() >= g_disk->get_num_images(),
         "contract: no disc is reported");
   check(g_disk->set_eject_state(false), "contract: close the tray with no disc");
   check(!g_disk->get_eject_state(), "contract: the tray is closed");
   check(g_disk->set_eject_state(true), "contract: eject again");

   /* Adding a slot after every disc was removed must not silently select
    * the new, empty slot. */
   check(g_disk->add_image_index(), "contract: add after removing all");
   check(g_disk->get_image_index() >= g_disk->get_num_images(),
         "contract: the new empty slot is not selected");
   check(!g_disk->set_image_index(0), "contract: the empty slot cannot be selected");
   check(g_disk->set_eject_state(false), "contract: closing with no disc works");
   check(!g_disk->get_eject_state(), "contract: the tray is closed");
   check(g_disk->set_eject_state(true), "contract: eject again");
   info.path = d1;
   check(g_disk->replace_image_index(0, &info), "contract: fill the slot");
   check(g_disk->set_image_index(0), "contract: select the filled slot");
   check(g_disk->set_eject_state(false), "contract: insert after filling");

   /* The boundary index is "no disc", not an array index. */
   check(g_disk->set_eject_state(true), "contract: eject for the boundary index");
   check(g_disk->set_image_index(UINT_MAX), "contract: UINT_MAX means no disc");
   check(g_disk->get_image_index() == UINT_MAX, "contract: UINT_MAX is reported");
   check(g_disk->add_image_index(), "contract: add with a UINT_MAX index");
   check(g_disk->get_image_index() >= g_disk->get_num_images(),
         "contract: the index stays no-disc after the add");
   check(g_disk->set_image_index(0), "contract: select slot 0 again");

   for (i = 0; i < DISK_MAX; i++)
      if (!g_disk->add_image_index())
         break;
   check(g_disk->get_num_images() == DISK_MAX, "contract: the list is at the limit");
   check(!g_disk->add_image_index(), "contract: the slot past the limit is refused");
   core->unload_game();
}

static void initial_test(struct core *core, const char *d1, const char *d2)
{
   char dir[4096];
   char m3u[4200];
   char text[2 * 4096 + 4];
   char longpath[PATH_MAX_LENGTH + 32];
   const char *slash;

   strncpy(dir, d1, sizeof(dir) - 1);
   dir[sizeof(dir) - 1] = 0;
   slash = strrchr(dir, '/');
   if (slash)
      dir[slash - dir] = 0;
   else
      strcpy(dir, ".");
   snprintf(m3u, sizeof(m3u), "%s/initial.m3u", dir);
   snprintf(text, sizeof(text), "%s\n%s\n", d1, d2);
   write_text(m3u, text);

   memset(longpath, 'a', sizeof(longpath) - 1);
   longpath[sizeof(longpath) - 1] = 0;

   /* Invalid arguments are refused before anything is remembered. */
   check(!g_disk->set_initial_image(0, NULL), "initial: a NULL path is refused");
   check(!g_disk->set_initial_image(0, ""), "initial: an empty path is refused");
   check(!g_disk->set_initial_image(DISK_MAX, d2),
         "initial: an index past DISK_MAX is refused");
   check(!g_disk->set_initial_image(0, longpath),
         "initial: a very long path is refused");

   /* The longest storable path fits exactly; one byte more does not. */
   longpath[PATH_MAX_LENGTH - 1] = 0;
   check(g_disk->set_initial_image(0, longpath),
         "initial: the longest path is accepted");
   longpath[PATH_MAX_LENGTH - 1] = 'a';
   longpath[PATH_MAX_LENGTH] = 0;
   check(!g_disk->set_initial_image(1, longpath),
         "initial: one byte over is refused");
   check(g_disk->set_initial_image(1, d2), "initial: a valid choice is accepted");
   check(!g_disk->set_initial_image(1, ""),
         "initial: an invalid call keeps the valid record");

   log_clear();
   check(load(core, m3u), "initial: the playlist loads");
   check(g_disk->get_image_index() == 1, "initial: disc 2 is selected");
   check(path_is(1, d2), "initial: the list names disc 2");
   check(log_count("disc2.bin") >= 1, "initial: disc 2 media was opened");
   core->unload_game();

   check(g_disk->set_initial_image(1, "/no-such-dir/other.cue"),
         "initial: a stale record is accepted for validation");
   check(load(core, m3u), "initial: the playlist loads with a stale record");
   check(g_disk->get_image_index() == 0, "initial: a mismatch falls back to disc 1");
   core->unload_game();

   check(g_disk->set_initial_image(5, d2),
         "initial: an out-of-range record is accepted for validation");
   check(load(core, m3u), "initial: the playlist loads with an out-of-range record");
   check(g_disk->get_image_index() == 0, "initial: out of range falls back to disc 1");
   core->unload_game();

   /* A failed load must not carry its initial-image record to the next. */
   check(g_disk->set_initial_image(1, d2),
         "initial: pending before a failed load");
   check(!load(core, "/no-such-dir/game.cue"), "initial: the load fails");
   check(load(core, m3u), "initial: the next playlist loads");
   check(g_disk->get_image_index() == 0,
         "initial: the failed load's record is gone");
   core->unload_game();
}

static void path_buffer_test(struct core *core, const char *d1)
{
   char buf[4096];
   char small[8];
   char tiny[3];
   size_t n;

   check(load(core, d1), "path: load");
   n = strlen(d1);
   check(!g_disk->get_image_path(0, NULL, 100), "path: a NULL buffer is refused");
   check(!g_disk->get_image_path(0, buf, 0), "path: a zero size is refused");
   check(!g_disk->get_image_path(0, buf, 1), "path: size 1 is refused");
   check(!g_disk->get_image_path(0, buf, n), "path: one byte short is refused");
   check(g_disk->get_image_path(0, buf, n + 1), "path: the exact size works");
   check(strcmp(buf, d1) == 0, "path: the exact size returns the whole path");
   check(g_disk->get_image_path(0, buf, sizeof(buf)), "path: a large buffer works");
   check(strcmp(buf, d1) == 0, "path: a large buffer returns the path");
   check(!g_disk->get_image_path(1, buf, sizeof(buf)),
         "path: an invalid index is refused");

   check(g_disk->get_image_label(0, small, sizeof(small)),
         "label: a normal buffer answers");
   check(strcmp(small, "disc1") == 0, "label: it is the name without extension");
   memset(tiny, 'x', sizeof(tiny));
   check(g_disk->get_image_label(0, tiny, sizeof(tiny)),
         "label: a tiny buffer still answers");
   check(tiny[sizeof(tiny) - 1] == 0, "label: the tiny buffer is terminated");
   check(!g_disk->get_image_label(1, small, sizeof(small)),
         "label: an invalid index is refused");
   check(!g_disk->get_image_label(0, NULL, 10), "label: a NULL buffer is refused");
   core->unload_game();
}

/* Finds a top-level state chunk by name. */
static int find_chunk(const unsigned char *state, size_t size, const char *name,
                      const unsigned char **payload, size_t *payload_len)
{
   size_t off = 0;

   while (off + 8 <= size)
   {
      char id[5];
      uint32_t len;
      memcpy(id, state + off, 4);
      id[4] = 0;
      memcpy(&len, state + off + 4, 4);
      if (off + 8 + len > size)
         return 0;
      if (strcmp(id, name) == 0)
      {
         *payload     = state + off + 8;
         *payload_len = len;
         return 1;
      }
      off += 8 + len;
   }
   return 0;
}

static int find_file(const char *dir, const char *prefix, const char *suffix,
                     char *out, size_t out_len)
{
   DIR *d = opendir(dir);
   struct dirent *e;

   if (!d)
      return 0;
   while ((e = readdir(d)) != NULL)
   {
      size_t n = strlen(e->d_name);
      if (   strncmp(e->d_name, prefix, strlen(prefix)) == 0
          && n >= strlen(suffix)
          && strcmp(e->d_name + n - strlen(suffix), suffix) == 0)
      {
         snprintf(out, out_len, "%s/%s", dir, e->d_name);
         closedir(d);
         return 1;
      }
   }
   closedir(d);
   return 0;
}

static int read_file(const char *path, unsigned char **data, long *size)
{
   FILE *f = fopen(path, "rb");
   long n;

   if (!f)
      return 0;
   fseek(f, 0, SEEK_END);
   n = ftell(f);
   fseek(f, 0, SEEK_SET);
   *data = (unsigned char *)malloc(n > 0 ? (size_t)n : 1);
   if (!*data || fread(*data, 1, (size_t)n, f) != (size_t)n)
   {
      fclose(f);
      free(*data);
      *data = NULL;
      return 0;
   }
   fclose(f);
   *size = n;
   return 1;
}

static void nvram_test(struct core *core, const char *d1, const char *d2)
{
   static const unsigned char marker[8] = { 0x4f, 0x50, 0x45, 0x52, 0x41, 0x21, 0x21 };
   char dir[4096];
   char per[4200];
   char m3u[4200];
   char text[2 * 4096 + 4];
   char srm[4096];
   char other[4096];
   unsigned char *srm_data = NULL;
   unsigned char *state = NULL;
   const unsigned char *mem = NULL;
   size_t mem_len = 0;
   size_t size;
   long srm_size = 0;
   FILE *f;
   const char *slash;

   strncpy(dir, d1, sizeof(dir) - 1);
   dir[sizeof(dir) - 1] = 0;
   slash = strrchr(dir, '/');
   if (slash)
      dir[slash - dir] = 0;
   else
      strcpy(dir, ".");
   snprintf(per, sizeof(per), "%s/opera/per_game", dir);
   snprintf(m3u, sizeof(m3u), "%s/nvram.m3u", dir);
   snprintf(text, sizeof(text), "%s\n%s\n", d1, d2);
   write_text(m3u, text);

   check(load(core, m3u), "nvram: load the playlist");
   check(g_disk->set_eject_state(true), "nvram: eject");
   check(append_and_select(d2), "nvram: select disc 2");
   check(g_disk->set_eject_state(false), "nvram: insert disc 2");
   core->unload_game();

   check(!find_file(per, "disc2.", ".srm", other, sizeof(other)),
         "nvram: swapping did not create a per-disc save");
   check(find_file(per, "nvram.", ".srm", srm, sizeof(srm)),
         "nvram: the save is named after the playlist");

   f = fopen(srm, "r+b");
   check(f != NULL, "nvram: the save file opens");
   if (f)
   {
      fseek(f, 0x1234, SEEK_SET);
      fwrite(marker, 1, sizeof(marker), f);
      fclose(f);
   }

   f = fopen(srm, "rb");
   if (f)
   {
      fseek(f, 0, SEEK_END);
      srm_size = ftell(f);
      fseek(f, 0, SEEK_SET);
      srm_data = (unsigned char *)malloc((size_t)srm_size);
      if (srm_data && fread(srm_data, 1, (size_t)srm_size, f) != (size_t)srm_size)
      {
         free(srm_data);
         srm_data = NULL;
      }
      fclose(f);
   }
   check(srm_data != NULL && srm_size > 0x1234, "nvram: the save was read back");

   check(load(core, m3u), "nvram: reload the playlist");
   size  = core->serialize_size();
   state = (unsigned char *)malloc(size);
   check(state && core->serialize(state, size), "nvram: serialize after reload");
   check(find_chunk(state, size, "MEM2", &mem, &mem_len), "nvram: MEM2 is in the state");
   check(srm_data && mem && mem_len >= (size_t)srm_size
         && memcmp(mem + mem_len - (size_t)srm_size, srm_data,
                   (size_t)srm_size) == 0,
         "nvram: the save file was loaded back");

   free(state);
   free(srm_data);
   core->unload_game();
}

/* A different disc resets the console once, at the next frame boundary,
 * and the NVRAM keeps its identity and contents. */
static void reset_test(struct core *core, const char *d1, const char *d2)
{
   struct retro_game_info info;
   char dir[4096];
   char per[4200];
   char srm[4096];
   char diff[512];
   unsigned char *nv_before = NULL;
   unsigned char *nv_after = NULL;
   long nv_size = 0;
   long nv_size_after = 0;
   size_t size;
   unsigned char *before = NULL;
   unsigned char *mid = NULL;
   unsigned char *after = NULL;
   const unsigned char *arm_a = NULL;
   const unsigned char *arm_b = NULL;
   const unsigned char *mem = NULL;
   size_t arm_a_len = 0;
   size_t arm_b_len = 0;
   size_t mem_len = 0;
   const char *slash;

   strncpy(dir, d1, sizeof(dir) - 1);
   dir[sizeof(dir) - 1] = 0;
   slash = strrchr(dir, '/');
   if (slash)
      dir[slash - dir] = 0;
   else
      strcpy(dir, ".");
   snprintf(per, sizeof(per), "%s/opera/per_game", dir);

   check(load(core, d1), "reset: load disc 1");
   run_frames(core, 60);
   check(find_file(per, "disc1.", ".srm", srm, sizeof(srm)),
         "reset: the NVRAM file exists");
   check(read_file(srm, &nv_before, &nv_size), "reset: it reads");

   size = core->serialize_size();
   before = (unsigned char *)malloc(size);
   mid = (unsigned char *)malloc(size);
   after = (unsigned char *)malloc(size);
   check(before && mid && after && size > 0, "reset: buffers");
   check(core->serialize(before, size), "reset: state before the swap");

   log_clear();
   check(g_disk->set_eject_state(true), "reset: eject");
   check(g_disk->add_image_index(), "reset: append disc 2");
   check(log_count("resetting after disc change") == 0,
         "reset: adding a disc does not reset");
   memset(&info, 0, sizeof(info));
   info.path = d2;
   check(g_disk->replace_image_index(1, &info), "reset: fill slot 1");
   check(log_count("resetting after disc change") == 0,
         "reset: replacing an image does not reset");
   check(g_disk->set_image_index(1), "reset: select disc 2");
   check(log_count("resetting after disc change") == 0,
         "reset: selecting a disc does not reset");
   check(g_disk->set_eject_state(false), "reset: insert disc 2");

   check(core->serialize(mid, size), "reset: state after the insert");
   check(states_preserved(before, mid, size, diff, sizeof(diff)),
         "reset: the callback itself does not reset");
   check(log_count("resetting after disc change") == 0,
         "reset: it waits for a frame boundary");

   run_frames(core, 1);
   check(log_count("resetting after disc change") == 1,
         "reset: one reset at the frame boundary");
   check(core->serialize(after, size), "reset: state after the reset");
   check(find_chunk(before, size, "ARM", &arm_a, &arm_a_len)
         && find_chunk(after, size, "ARM", &arm_b, &arm_b_len)
         && arm_a_len == arm_b_len
         && memcmp(arm_a, arm_b, arm_a_len) != 0,
         "reset: the CPU state was restarted");

   run_frames(core, 30);
   check(log_count("resetting after disc change") == 1,
         "reset: no second reset");
   check(g_disk->get_num_images() == 2 && g_disk->get_image_index() == 1,
         "reset: the disc list and index are kept");

   /* Reinserting the same disc must not reset again. */
   check(g_disk->set_eject_state(true), "reset: eject for the same disc");
   check(g_disk->set_eject_state(false), "reset: insert the same disc");
   run_frames(core, 5);
   check(log_count("resetting after disc change") == 1,
         "reset: the same disc does not reset");

   /* A failed insert must not reset, and a retry on a real change must. */
   check(g_disk->set_eject_state(true), "reset: eject for a bad disc");
   check(g_disk->add_image_index(), "reset: append a bad slot");
   info.path = "/no-such-dir/no-disc.cue";
   check(g_disk->replace_image_index(2, &info), "reset: fill the bad slot");
   check(g_disk->set_image_index(2), "reset: select the bad disc");
   check(!g_disk->set_eject_state(false), "reset: the bad insert fails");
   run_frames(core, 5);
   check(log_count("resetting after disc change") == 1,
         "reset: a failed insert does not reset");
   check(g_disk->set_image_index(0), "reset: retry with disc 1");
   check(g_disk->set_eject_state(false), "reset: insert disc 1");
   run_frames(core, 1);
   check(log_count("resetting after disc change") == 2,
         "reset: the retry resets");
   check(g_disk->set_eject_state(true), "reset: eject for disc 2 again");
   check(g_disk->set_image_index(1), "reset: select disc 2 again");
   check(g_disk->set_eject_state(false), "reset: insert disc 2 again");
   run_frames(core, 1);
   check(log_count("resetting after disc change") == 3,
         "reset: consecutive swaps reset each time");

   check(find_file(per, "disc1.", ".srm", srm, sizeof(srm))
         && !find_file(per, "disc2.", ".srm", srm, sizeof(srm)),
         "reset: the save identity is still disc 1's");
   check(find_file(per, "disc1.", ".srm", srm, sizeof(srm))
         && read_file(srm, &nv_after, &nv_size_after),
         "reset: the NVRAM file reads after the reset");
   check(nv_size == nv_size_after
         && memcmp(nv_before, nv_after, (size_t)nv_size) == 0,
         "reset: the NVRAM file content is unchanged");
   check(find_chunk(after, size, "MEM2", &mem, &mem_len)
         && mem_len >= (size_t)nv_size
         && memcmp(mem + mem_len - (size_t)nv_size, nv_after,
                   (size_t)nv_size) == 0,
         "reset: in-memory NVRAM matches the file");

   free(before);
   free(mid);
   free(after);
   free(nv_before);
   free(nv_after);
   core->unload_game();
}

/* Duplicate list entries of the same media must not turn into a reset
 * when one of them is removed. */
static void duplicate_test(struct core *core, const char *d1)
{
   struct retro_game_info info;

   check(load(core, d1), "duplicate: load disc 1");
   log_clear();
   check(g_disk->set_eject_state(true), "duplicate: eject");
   check(g_disk->add_image_index(), "duplicate: add a second entry");
   memset(&info, 0, sizeof(info));
   info.path = d1;
   check(g_disk->replace_image_index(1, &info), "duplicate: same path at index 1");
   check(g_disk->set_image_index(1), "duplicate: select index 1");
   check(g_disk->set_eject_state(false), "duplicate: insert");
   run_frames(core, 1);
   check(log_count("resetting after disc change") == 0,
         "duplicate: the same path at another index does not reset");

   check(g_disk->set_eject_state(true), "duplicate: eject again");
   check(g_disk->replace_image_index(0, NULL), "duplicate: remove index 0");
   check(g_disk->set_image_index(0), "duplicate: select the shifted entry");
   check(g_disk->set_eject_state(false), "duplicate: insert again");
   run_frames(core, 1);
   check(log_count("resetting after disc change") == 0,
         "duplicate: removal and reinsert do not reset");
   core->unload_game();
}

/* An NVRAM change made in memory, never saved, must reach the same file
 * and survive the automatic reset of a disc change. */
static void nvram_unsaved_test(struct core *core, const char *d1, const char *d2)
{
   static const unsigned char marker[16] = {
      'U', 'N', 'S', 'A', 'V', 'E', 'D', '-', 'N', 'V', 'R', 'A', 'M', '!', '!', '!'
   };
   struct retro_game_info info;
   char dir[4096];
   char per[4200];
   char m3u[4200];
   char text[2 * 4096 + 4];
   char srm[4096];
   unsigned char *file_after = NULL;
   unsigned char *state = NULL;
   const unsigned char *mem = NULL;
   size_t mem_len = 0;
   size_t size;
   size_t nvram_size = 0;
   uint32_t ram_bytes = 0;
   long file_size_after = 0;
   const char *slash;
   int found = 0;
   long i;

   strncpy(dir, d1, sizeof(dir) - 1);
   dir[sizeof(dir) - 1] = 0;
   slash = strrchr(dir, '/');
   if (slash)
      dir[slash - dir] = 0;
   else
      strcpy(dir, ".");
   snprintf(per, sizeof(per), "%s/opera/per_game", dir);
   snprintf(m3u, sizeof(m3u), "%s/unsaved-nvram.m3u", dir);
   snprintf(text, sizeof(text), "%s\n%s\n", d1, d2);
   write_text(m3u, text);

   check(load(core, m3u), "unsaved nvram: load the playlist");
   run_frames(core, 30);

   size  = core->serialize_size();
   state = (unsigned char *)malloc(size);
   check(state && core->serialize(state, size), "unsaved nvram: serialize");
   check(find_chunk(state, size, "MEM2", &mem, &mem_len) && mem_len > 5,
         "unsaved nvram: MEM2 holds the NVRAM");
   if (mem && mem_len > 5)
   {
      /* MEM2 is cfg (u8), DRAM size (u32 LE), DRAM, NVRAM. */
      ram_bytes = (uint32_t)mem[1] | ((uint32_t)mem[2] << 8)
                | ((uint32_t)mem[3] << 16) | ((uint32_t)mem[4] << 24);
      if (mem_len > (size_t)ram_bytes + 5)
         nvram_size = mem_len - 5 - (size_t)ram_bytes;
   }
   check(nvram_size > 0x1000 && nvram_size < mem_len,
         "unsaved nvram: the NVRAM size is known");
   if (nvram_size)
      memcpy((void *)(mem + mem_len - nvram_size + 0x100),
             marker, sizeof(marker));
   check(core->unserialize(state, size),
         "unsaved nvram: the modified state loads");

   /* No explicit save: the disc change has to carry the in-memory NVRAM. */
   check(g_disk->set_eject_state(true), "unsaved nvram: eject");
   check(g_disk->add_image_index(), "unsaved nvram: append disc 2");
   memset(&info, 0, sizeof(info));
   info.path = d2;
   check(g_disk->replace_image_index(1, &info), "unsaved nvram: fill slot 1");
   check(g_disk->set_image_index(1), "unsaved nvram: select disc 2");
   check(g_disk->set_eject_state(false), "unsaved nvram: insert disc 2");
   run_frames(core, 1);

   check(core->serialize(state, size), "unsaved nvram: serialize after");
   check(find_chunk(state, size, "MEM2", &mem, &mem_len)
         && mem_len >= nvram_size,
         "unsaved nvram: MEM2 after the reset");
   check(nvram_size && mem
         && memcmp(mem + mem_len - nvram_size + 0x100,
                   marker, sizeof(marker)) == 0,
         "unsaved nvram: the in-memory update survived the reset");

   check(find_file(per, "unsaved-nvram.", ".srm", srm, sizeof(srm))
         && read_file(srm, &file_after, &file_size_after),
         "unsaved nvram: the same file reads after");
   if (file_after)
      for (i = 0; i + (long)sizeof(marker) <= file_size_after; i++)
         if (memcmp(file_after + i, marker, sizeof(marker)) == 0)
         {
            found = 1;
            break;
         }
   check(found, "unsaved nvram: the update was saved to the same file");

   free(file_after);
   free(state);
   core->unload_game();
}

int main(int argc, char **argv)
{
   struct core core;
   struct retro_game_info info;
   static char save_dir[4096];
   const char *slash;
   int i;

   if (argc < 8)
   {
      fprintf(stderr, "usage: %s <core.so> <disc1.cue> <disc2.cue> <disc3.cue> "
            "<game.iso> <missing.cue> <corrupt.cue> [<disc1.chd> <disc2.chd>]\n",
            argv[0]);
      return 2;
   }

   /* Saves go next to the test discs, in the runner's work directory. */
   strncpy(save_dir, argv[2], sizeof(save_dir) - 1);
   slash = strrchr(save_dir, '/');
   if (slash)
      save_dir[slash - save_dir] = 0;
   else
      strcpy(save_dir, ".");
   g_system_dir = save_dir;
   g_save_dir   = save_dir;

   if (!core_open(&core, argv[1]))
      return 3;

   core.set_environment(env_cb);
   core.set_video_refresh(video_cb);
   core.set_audio_sample(audio_cb);
   core.set_audio_sample_batch(audio_batch_cb);
   core.set_input_poll(input_poll_cb);
   core.set_input_state(input_state_cb);
   core.init();

   /* A core that supports no content must survive a load without one. */
   check(load(&core, NULL), "load without content");
   check(g_disk != NULL, "the interface is there without content");
   core.unload_game();

   /* ---- one disc, then a second appended ---- */
   {
      int loaded = load(&core, argv[2]);
      check(loaded, "load disc 1 (CUE/BIN)");
      check(g_disk != NULL, "core registered the extended disk interface");
      if (!loaded)
      {
         printf("FATAL[3]: the core did not load disc 1\n");
         core.deinit();
         dlclose(core.handle);
         return 3;
      }
      if (g_disk == NULL)
      {
         printf("FATAL[3]: the core registered no disk interface\n");
         /* The content is loaded: the lifecycle is unload, deinit,
          * dlclose.  Skipping the unload leaks the core's game state. */
         core.unload_game();
         core.deinit();
         dlclose(core.handle);
         return 3;
      }
   }
   check(g_disk->get_num_images() == 1, "one image after load");
   check(path_is(0, argv[2]), "image 0 is disc 1");
   check(g_disk->get_image_index() == 0, "index starts at 0");
   check(!g_disk->get_eject_state(), "tray starts closed");

   check(!g_disk->set_image_index(1), "selecting a disc with the tray closed is refused");
   memset(&info, 0, sizeof(info));
   info.path = argv[3];
   check(!g_disk->replace_image_index(0, &info),
         "replacing with the tray closed is refused");

   check(g_disk->set_eject_state(true), "eject to manage the disc list");
   check(g_disk->add_image_index(), "append an image slot");
   check(g_disk->get_num_images() == 2, "two images after append");
   check(g_disk->replace_image_index(1, &info), "fill slot 1 with disc 2");
   check(path_is(1, argv[3]), "image 1 is disc 2");
   check(g_disk->set_image_index(1), "select image 1");
   check(g_disk->get_image_index() == 1, "index is 1");
   check(g_disk->set_image_index(2), "an index past the list means no disc");
   check(g_disk->get_image_index() == 2, "the no-disc index is reported");
   check(g_disk->set_image_index(1), "select image 1 again");

   /* ---- tray close swaps the media ---- */
   log_clear();
   check(g_disk->get_eject_state(), "tray is open");
   check(g_disk->set_eject_state(false), "insert disc 2");
   check(!g_disk->get_eject_state(), "tray is closed");
   check(log_count("stateful swapped image") == 1, "one swap for disc 2");
   check(log_count("disc2.cue") >= 1, "the swap opened disc 2");

   /* ---- inserting the same index again does not re-swap ---- */
   check(g_disk->set_eject_state(true), "eject again");
   check(g_disk->set_eject_state(false), "insert the same disc");
   check(log_count("stateful swapped image") == 1, "same disc not swapped twice");
   /* With the deferred eject the drive was never emptied, so this is the
    * no-op path; a read shows the media is still there. */
   log_clear();
   run_frames(&core, 60);
   check(log_count("disc_blocks=2400") > 0,
         "same-index insert keeps the media readable");

   /* ---- and back to disc 1 ---- */
   log_clear();
   check(g_disk->set_eject_state(true), "eject for disc 1");
   check(g_disk->set_image_index(0), "select image 0");
   check(g_disk->set_eject_state(false), "insert disc 1");
   check(log_count("stateful swapped image") == 1, "a second swap happened");
   check(log_count("disc1.cue") >= 1, "the swap opened disc 1");

   /* ---- a bad image fails, leaves the tray open, media still usable ---- */
   log_clear();
   check(g_disk->set_eject_state(true), "eject before the bad image");
   check(g_disk->add_image_index(), "append a bad image slot");
   info.path = argv[6];
   check(g_disk->replace_image_index(2, &info), "fill slot 2 with a bad path");
   check(g_disk->set_image_index(2), "select the bad image");
   check(!g_disk->set_eject_state(false), "inserting the bad image fails");
   check(g_disk->get_eject_state(), "the tray stays open on failure");
   check(log_count("stateful swap failed") == 1, "the failure was logged");
   check(g_disk->set_image_index(1), "select disc 2 again");
   check(g_disk->set_eject_state(false), "insert disc 2 after the failure");
   check(log_count("stateful swapped image") == 1, "the swap works after failure");

   core.unload_game();

   /* ---- the Disk Control API contract ---- */
   contract_test(&core, argv[2], argv[3], argv[4]);

   /* ---- the frontend's last-used disc ---- */
   initial_test(&core, argv[2], argv[3]);
   path_buffer_test(&core, argv[2]);

   /* ---- NVRAM follows the playlist, and comes back from the file ---- */
   nvram_test(&core, argv[2], argv[3]);
   reset_test(&core, argv[2], argv[3]);
   duplicate_test(&core, argv[2]);
   nvram_unsaved_test(&core, argv[2], argv[3]);

   /* ---- three more discs, cycled back and forth ---- */
   check(load(&core, argv[2]), "multi: load disc 1");
   check(append_and_select(argv[3]), "multi: append disc 2");
   check(append_and_select(argv[4]), "multi: append disc 3");
   check(g_disk->get_num_images() == 3, "multi: three images");
   check(g_disk->add_image_index(), "multi: a fourth slot");
   info.path = argv[2];
   check(g_disk->replace_image_index(3, &info), "multi: slot 3 is disc 1 again");
   check(g_disk->get_num_images() == 4, "multi: four images");
   log_clear();
   for (i = 0; i < 4; i++)
   {
      /* Start on a different disc each time: the first insert of the
       * disc already in the drive is a restore, not a swap. */
      unsigned sel = (i + 1) & 3;
      check(g_disk->set_eject_state(true), "multi: eject");
      check(g_disk->set_image_index(sel), "multi: select");
      check(g_disk->set_eject_state(false), "multi: insert");
   }
   /* slot 3 holds disc 1 again: the same media is not reloaded */
   check(log_count("stateful swapped image") == 3,
         "multi: three swaps, the duplicate disc is not reloaded");
   core.unload_game();

   /* ---- swapping while the 3DO is reading the disc ---- */
   check(load(&core, argv[2]), "busy: load disc 1");
   run_frames(&core, 60);
   check(append_and_select(argv[3]), "busy: append disc 2");
   log_clear();
   check(g_disk->set_eject_state(true), "busy: eject");
   check(g_disk->set_eject_state(false), "busy: insert");
   run_frames(&core, 30);
   check(log_count("stateful swapped image") == 1, "busy: the swap happened");
   check(g_disk->set_eject_state(true), "busy: eject again");
   check(g_disk->set_image_index(0), "busy: back to disc 1");
   check(g_disk->set_eject_state(false), "busy: insert disc 1");
   {
      unsigned frames_before = g_frames;
      log_clear();
      run_frames(&core, 30);
      check(g_frames > frames_before, "busy: frames still run after the swaps");
   }
   core.unload_game();

   /* ---- CPU, RAM and NVRAM are untouched by a swap ---- */
   state_test(&core, argv[2], argv[3]);

   /* ---- many swaps in a row (leaks show under ASan at exit) ---- */
   check(load(&core, argv[2]), "repeat: load disc 1");
   check(append_and_select(argv[3]), "repeat: append disc 2");
   for (i = 0; i < 20; i++)
   {
      check(g_disk->set_eject_state(true), "repeat: eject");
      check(g_disk->set_image_index((unsigned)(i & 1)), "repeat: select");
      check(g_disk->set_eject_state(false), "repeat: insert");
   }
   core.unload_game();

   /* ---- swap bookkeeping does not leak across content loads ---- */
   check(load(&core, argv[2]), "reload: load disc 1");
   check(append_and_select(argv[3]), "reload: append disc 2");
   check(g_disk->set_eject_state(true), "reload: eject");
   check(g_disk->set_eject_state(false), "reload: insert disc 2");
   core.unload_game();
   check(load(&core, argv[2]), "reload: load disc 1 again");
   check(append_and_select(argv[3]), "reload: append disc 2 again");
   log_clear();
   check(g_disk->set_eject_state(true), "reload: eject again");
   check(g_disk->set_eject_state(false), "reload: insert disc 2 again");
   check(log_count("stateful swapped image") == 1,
         "reload: a new content load forgets the old swap");
   core.unload_game();

   /* ---- replacing the image in the drive forces a new swap ---- */
   check(load(&core, argv[2]), "replace: load disc 1");
   check(append_and_select(argv[3]), "replace: append disc 2");
   check(g_disk->set_eject_state(false), "replace: insert disc 2");
   info.path = argv[4];
   check(g_disk->set_eject_state(true), "replace: eject again");
   check(g_disk->replace_image_index(1, &info), "replace: slot 1 is now disc 3");
   log_clear();
   check(g_disk->set_eject_state(false), "replace: insert disc 3");
   check(log_count("stateful swapped image") == 1,
         "replace: a replaced image is opened, not skipped");
   check(log_count("disc3.cue") >= 1, "replace: the swap opened disc 3");
   core.unload_game();

   /* ---- a raw ISO loads too ---- */
   check(load(&core, argv[5]), "load a raw ISO");
   check(g_disk != NULL && g_disk->get_num_images() == 1, "ISO: one image");
   check(path_is(0, argv[5]), "ISO: image 0 is the ISO");
   core.unload_game();

   /* ---- a corrupt image is refused ---- */
   check(!load(&core, argv[7]), "a corrupt image fails to load");

   /* ---- CHD: initial load, CHD->CHD, CHD->CUE, CUE->CHD ---- */
   if (argc >= 10)
   {
      check(load(&core, argv[8]), "CHD: load disc 1 as CHD");
      check(g_disk && g_disk->get_num_images() == 1, "CHD: one image");
      check(append_and_select(argv[9]), "CHD: append disc 2 as CHD");
      log_clear();
      check(g_disk->set_eject_state(true), "CHD: eject");
      check(g_disk->set_eject_state(false), "CHD: insert (CHD -> CHD)");
      check(log_count("stateful swapped image") == 1, "CHD: CHD->CHD swap");
      check(append_and_select(argv[2]), "CHD: append disc 1 as CUE");
      check(g_disk->set_eject_state(true), "CHD: eject");
      check(g_disk->set_eject_state(false), "CHD: insert (CHD -> CUE)");
      check(log_count("stateful swapped image") == 2, "CHD: CHD->CUE swap");
      check(append_and_select(argv[9]), "CHD: append disc 2 as CHD again");
      check(g_disk->set_eject_state(true), "CHD: eject");
      check(g_disk->set_eject_state(false), "CHD: insert (CUE -> CHD)");
      check(log_count("stateful swapped image") == 3, "CHD: CUE->CHD swap");
      core.unload_game();

      state_test(&core, argv[8], argv[9]);
   }
   else
      printf("SKIP: CHD checks (no CHD images given)\n");

   /* ---- M3U playlists ---- */
   {
      char m3u[4200];
      char tmp[2 * 4096 + 4];
      char spaced[4200];
      char japanese[4200];

      snprintf(m3u, sizeof(m3u), "%s/relative.m3u", save_dir);
      write_text(m3u, "disc1.cue\ndisc2.cue\n");
      check(load(&core, m3u), "M3U: relative entries load");
      check(g_disk && g_disk->get_num_images() == 2, "M3U: two images");
      check(path_is(0, argv[2]) && path_is(1, argv[3]),
            "M3U: entries resolved against the playlist");
      check(g_disk->set_eject_state(true), "M3U: eject");
      check(g_disk->set_image_index(1), "M3U: select disc 2");
      check(g_disk->set_eject_state(false), "M3U: insert disc 2");
      core.unload_game();

      snprintf(m3u, sizeof(m3u), "%s/absolute.m3u", save_dir);
      snprintf(tmp, sizeof(tmp), "%s\n%s\n", argv[2], argv[3]);
      write_text(m3u, tmp);
      check(load(&core, m3u), "M3U: absolute entries load");
      check(g_disk && g_disk->get_num_images() == 2, "M3U: absolute two images");
      check(path_is(0, argv[2]) && path_is(1, argv[3]),
            "M3U: absolute entries kept");
      core.unload_game();

      snprintf(m3u, sizeof(m3u), "%s/crlf.m3u", save_dir);
      write_text(m3u, "#EXTM3U\r\n\r\n  disc1.cue  \r\ndisc2.cue\r\n");
      check(load(&core, m3u), "M3U: CRLF, comments and blanks load");
      check(g_disk && g_disk->get_num_images() == 2, "M3U: CRLF two images");
      check(path_is(0, argv[2]) && path_is(1, argv[3]),
            "M3U: CRLF lines trimmed");
      core.unload_game();

      snprintf(spaced, sizeof(spaced), "%s/disc 2 (space).cue", save_dir);
      snprintf(japanese, sizeof(japanese), "%s/\343\203\207\343\202\243\343\202\271\343\202\2572.cue", save_dir);
      copy_file(argv[3], spaced);
      copy_file(argv[3], japanese);
      snprintf(m3u, sizeof(m3u), "%s/names.m3u", save_dir);
      snprintf(tmp, sizeof(tmp), "disc 2 (space).cue\n\343\203\207\343\202\243\343\202\271\343\202\2572.cue\n");
      write_text(m3u, tmp);
      check(load(&core, m3u), "M3U: spaces and UTF-8 names load");
      check(g_disk && g_disk->get_num_images() == 2, "M3U: named two images");
      check(path_is(0, spaced) && path_is(1, japanese),
            "M3U: names kept whole");
      core.unload_game();

      snprintf(m3u, sizeof(m3u), "%s/missing-entry.m3u", save_dir);
      snprintf(tmp, sizeof(tmp), "%s\n%s\n", argv[6], argv[3]);
      write_text(m3u, tmp);
      check(load(&core, m3u), "M3U: a missing entry is skipped");
      check(g_disk && g_disk->get_num_images() == 1, "M3U: one image left");
      check(path_is(0, argv[3]), "M3U: the good entry is the image");
      core.unload_game();

      snprintf(m3u, sizeof(m3u), "%s/all-missing.m3u", save_dir);
      snprintf(tmp, sizeof(tmp), "%s\n", argv[6]);
      write_text(m3u, tmp);
      check(!load(&core, m3u), "M3U: a playlist with no usable image fails");

      if (argc >= 10)
      {
         snprintf(m3u, sizeof(m3u), "%s/mixed.m3u", save_dir);
         snprintf(tmp, sizeof(tmp), "%s\n%s\n", argv[2], argv[9]);
         write_text(m3u, tmp);
         check(load(&core, m3u), "M3U: CUE and CHD together load");
         check(g_disk && g_disk->get_num_images() == 2,
               "M3U: mixed two images");
         check(g_disk->set_eject_state(true), "M3U: mixed eject");
         check(g_disk->set_image_index(1), "M3U: mixed select CHD");
         check(g_disk->set_eject_state(false), "M3U: mixed insert CHD");
         core.unload_game();
      }
   }

   /* ---- a slot added after a reload has no stale path ---- */
   check(load(&core, argv[2]), "empty slot: load disc 1");
   core.unload_game();
   check(load(&core, argv[2]), "empty slot: load again");
   check(g_disk->add_image_index(), "empty slot: append");
   {
      char path[4096];
      check(!g_disk->get_image_path(1, path, sizeof(path)),
            "empty slot: get_image_path refuses the empty slot");
   }
   core.unload_game();

   check(!g_shutdown, "the core did not ask to shut down");

   core.deinit();
   dlclose(core.handle);

   printf("\n%d passed, %d failed\n", g_pass, g_fail);
   return g_fail ? 1 : 0;
}
