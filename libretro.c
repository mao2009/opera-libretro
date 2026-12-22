#include "file/file_path.h"
#include "libretro.h"
#include "libretro_core_options.h"
#include "retro_dirent.h"
#include "retro_miscellaneous.h"
#include "streams/file_stream.h"

#include "lr_input.h"
#include "lr_input_crosshair.h"
#include "lr_input_descs.h"
#include "opera_lr_callbacks.h"
#include "opera_lr_dsp.h"
#include "opera_lr_nvram.h"
#include "opera_lr_opts.h"
#include "retro_cdimage.h"

#include "libopera/opera_3do.h"
#include "libopera/opera_arm.h"
#include "libopera/opera_bios.h"
#include "libopera/opera_cdrom.h"
#include "libopera/opera_xbus_cdrom_plugin.h"
#include "libopera/opera_clock.h"
#include "libopera/opera_core.h"
#include "libopera/opera_log.h"
#include "libopera/opera_madam.h"
#include "libopera/opera_mem.h"
#include "libopera/opera_nvram.h"
#include "libopera/opera_pbus.h"
#include "libopera/opera_region.h"
#include "libopera/opera_vdlp.h"
#include "libopera/prng16.h"
#include "libopera/prng32.h"

#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <ctype.h>

#include <string/stdstring.h>

#define CDIMAGE_SECTOR_SIZE 2048

typedef enum retro_reset_flags_t
{
  RETRO_RESET_FLAG_NONE       = 0,
  RETRO_RESET_FLAG_SAVE_NVRAM = (1 << 0)
} retro_reset_flags_t;

static cdimage_t  CDIMAGE;
static uint32_t   CDIMAGE_SECTOR;
static char      *g_GAME_INFO_PATH = NULL;

static void ode_root_set_for_path(const char *path_);

#define DISK_MAX 16
static char       g_DISK_PATHS[DISK_MAX][PATH_MAX_LENGTH];
static char       g_DISK_LABELS[DISK_MAX][128];
static unsigned   g_DISK_COUNT = 0;
static unsigned   g_DISK_INDEX = 0;
static bool       g_DISK_EJECTED = false;
/* g_DISK_MEDIA_PATH names the image last put in the drive while
 * g_DISK_MEDIA_LOADED. The tray can be open without touching the drive:
 * a media change is deferred until the insert is confirmed, so opening and
 * closing on the same disc leaves the running game alone. g_DISK_INDEX is
 * what the frontend selected, which can differ while the tray is open. */
static bool       g_DISK_MEDIA_LOADED = false;
static unsigned   g_DISK_MEDIA_INDEX = 0;
static char       g_DISK_MEDIA_PATH[PATH_MAX_LENGTH];
/* A different disc was latched: restart the console at the next frame
 * boundary, once. */
static bool       g_RESET_PENDING = false;
static bool       g_DISK_CONTENT_LOADED = false;
/* set_initial_image() comes before the content, so its choice waits
 * for the image list retro_load_game builds. */
static bool       g_DISK_PENDING_VALID = false;
static unsigned   g_DISK_PENDING_INDEX = 0;
static char       g_DISK_PENDING_PATH[PATH_MAX_LENGTH];
static struct retro_disk_control_ext_callback g_DISK_CB;
static struct retro_disk_control_callback     g_DISK_BASIC_CB;

static void disk_control_register(void);

static
void
retro_environment_set_support_no_game(void)
{
  bool support_no_game = true;

  retro_environment_cb(RETRO_ENVIRONMENT_SET_SUPPORT_NO_GAME,&support_no_game);
}

static
void
retro_environment_set_controller_info(void)
{
  static const struct retro_controller_description port[] =
    {
      { "3DO Joypad",        RETRO_DEVICE_JOYPAD },
      { "3DO Flightstick",   RETRO_DEVICE_FLIGHTSTICK },
      { "3DO Mouse",         RETRO_DEVICE_MOUSE  },
      { "3DO Lightgun",      RETRO_DEVICE_LIGHTGUN },
      { "Arcade Lightgun",   RETRO_DEVICE_ARCADE_LIGHTGUN },
      { "Orbatak Trackball", RETRO_DEVICE_ORBATAK_TRACKBALL },
    };

  static const struct retro_controller_info ports[LR_INPUT_MAX_DEVICES+1] =
    {
      {port, 6},
      {port, 6},
      {port, 6},
      {port, 6},
      {port, 6},
      {port, 6},
      {port, 6},
      {port, 6},
      {NULL, 0}
    };

  retro_environment_cb(RETRO_ENVIRONMENT_SET_CONTROLLER_INFO,(void*)ports);
}

/* Negotiate the newest frontend VFS. Only v7 and later can lend a
 * mapping; path and directory helpers require v3. */
static
void
retro_vfs_initialize(void)
{
  struct retro_vfs_interface_info vfs_info;
  uint32_t version;

  for(version = 7; version >= FILESTREAM_REQUIRED_VFS_VERSION; version--)
    {
      vfs_info.required_interface_version = version;
      vfs_info.iface                      = NULL;

      if(retro_environment_cb(RETRO_ENVIRONMENT_GET_VFS_INTERFACE,&vfs_info) &&
         (vfs_info.iface != NULL))
        {
          filestream_vfs_init(&vfs_info);
          retro_cdimage_set_vfs_version(vfs_info.required_interface_version);
          if(version >= 3)
            {
              path_vfs_init(&vfs_info);
              dirent_vfs_init(&vfs_info);
            }
          return;
        }
    }
}

void
retro_set_environment(retro_environment_t cb_)
{
  opera_lr_callbacks_set_environment(cb_);

  retro_vfs_initialize();
  retro_environment_set_controller_info();
  libretro_init_core_options();
  libretro_set_core_options();
  retro_environment_set_support_no_game();
  /* Before content load, so the frontend can offer the last-used disc
   * through set_initial_image(). */
  disk_control_register();
}

void
retro_set_video_refresh(retro_video_refresh_t cb_)
{
  opera_lr_callbacks_set_video_refresh(cb_);
}

void
retro_set_audio_sample(retro_audio_sample_t cb_)
{
  opera_lr_callbacks_set_audio_sample(cb_);
}

void
retro_set_audio_sample_batch(retro_audio_sample_batch_t cb_)
{
  opera_lr_callbacks_set_audio_sample_batch(cb_);
}

void
retro_set_input_poll(retro_input_poll_t cb_)
{
  opera_lr_callbacks_set_input_poll(cb_);
}

void
retro_set_input_state(retro_input_state_t cb_)
{
  opera_lr_callbacks_set_input_state(cb_);
}

static
uint32_t
cdimage_get_size(void)
{
  return retro_cdimage_get_number_of_logical_blocks(&CDIMAGE);
}

static
void
cdimage_set_sector(const uint32_t sector_)
{
  CDIMAGE_SECTOR = sector_;
}

static
void
cdimage_read_sector(void  *buf_,
                    size_t len_)
{
  retro_cdimage_read_sector(&CDIMAGE,CDIMAGE_SECTOR,buf_,len_);
}

static
void
cdimage_get_toc(uint8_t  *track_first_,
                uint8_t  *track_last_,
                uint8_t  *disc_id_,
                void     *disc_toc_,
                uint32_t  disc_toc_size_)
{
  retro_cdimage_get_toc(&CDIMAGE,
                        track_first_,
                        track_last_,
                        disc_id_,
                        disc_toc_,
                        disc_toc_size_);
}

static
void
content_runtime_reset(void)
{
  cdimage_set_sector(0);
  opera_cdrom_ode_set_root(NULL);
}

static
void*
libopera_callback(int   cmd_,
                  void *data_)
{
  switch(cmd_)
    {
    case EXT_DSP_TRIGGER:
      opera_lr_dsp_process();
      break;
    default:
      break;
    }

  return NULL;
}

#ifndef GIT_VERSION
#define GIT_VERSION ""
#endif
void
retro_get_system_info(struct retro_system_info *info_)
{
  memset(info_,0,sizeof(*info_));

  info_->library_name     = "Opera";
  info_->library_version  = "1.0.0" GIT_VERSION;
  info_->need_fullpath    = true;
  info_->valid_extensions = "iso|bin|chd|cue|m3u";
}

size_t
retro_serialize_size(void)
{
  return opera_3do_state_size();
}

bool
retro_serialize(void   *data_,
                size_t  size_)
{
  uint32_t size;

  if(size_ == 0)
    return false;

  size = opera_3do_state_save(data_,size_);

  return (size == size_);
}

bool
retro_unserialize(void const *data_,
                  size_t      size_)
{
  uint32_t size;
  uint32_t backup_size;
  uint32_t restore_size;
  void *backup_state;

  /*
   * A current-format state is checked first and then loaded: a state
   * that validates is one the load accepts in full, so there is
   * nothing to roll back and no need to save the running state first.
   * That backup was a full serialize into a fresh allocation the size
   * of a state on every load -- twice the work for run-ahead and
   * rewind, which load every frame. Anything else (an older format,
   * a state that does not validate) takes the backup path below, which
   * leaves the running state as it was if the load fails.
   */
  if(opera_3do_state_validate(data_,size_))
    {
      size = opera_3do_state_load(data_,size_);
      if(size != size_)
        opera_log_printf(OPERA_LOG_ERROR,
                         "[Opera]: state validated but failed to load\n");
      return (size == size_);
    }

  backup_state = malloc(retro_serialize_size());
  if(backup_state == NULL)
    return false;
  backup_size = retro_serialize_size();
  size = retro_serialize(backup_state,backup_size);
  if(size)
    {
      size = opera_3do_state_load(data_,size_);
      if(size != size_)
        {
          restore_size = opera_3do_state_load(backup_state,backup_size);
          if(restore_size != backup_size)
            opera_log_printf(OPERA_LOG_ERROR,
                             "[Opera]: failed to restore previous state after unsuccessful state load\n");
          size = 0;
        }
    }

  free(backup_state);

  return (size == size_);
}

void
retro_cheat_reset(void)
{
}

void
retro_cheat_set(unsigned    index_,
                bool        enabled_,
                const char *code_)
{
}

void
retro_set_controller_port_device(unsigned port_,
                                 unsigned device_)
{
  lr_input_device_set_with_descs(port_,device_);
}

static
enum retro_pixel_format
vdlp_pixel_format_to_libretro(vdlp_pixel_format_e pf_)
{
  switch (pf_)
    {
    case VDLP_PIXEL_FORMAT_0RGB1555:
      return RETRO_PIXEL_FORMAT_0RGB1555;
    case VDLP_PIXEL_FORMAT_RGB565:
      return RETRO_PIXEL_FORMAT_RGB565;
    case VDLP_PIXEL_FORMAT_XRGB8888:
      return RETRO_PIXEL_FORMAT_XRGB8888;
    }

  return RETRO_PIXEL_FORMAT_XRGB8888;
}

static
int
set_pixel_format(void)
{
  int rv;
  enum retro_pixel_format fmt;

  fmt = vdlp_pixel_format_to_libretro(g_OPTS.vdlp_pixel_format);
  rv  = retro_environment_cb(RETRO_ENVIRONMENT_SET_PIXEL_FORMAT,&fmt);
  if(rv == 0)
    {
      retro_log_printf_cb(RETRO_LOG_ERROR,
                          "[Opera]: pixel format is not supported.\n");
      return -1;
    }

  return 0;
}

static
int
print_cdimage_open_fail(const char *path_)
{
  retro_log_printf_cb(RETRO_LOG_ERROR,
                      "[Opera]: failure opening image - %s\n",
                      path_);
  return -1;
}

static
int
open_cdimage_path(const char *path_)
{
  int rv;

  if(path_ == NULL)
    return 0;

  rv = retro_cdimage_open(path_,&CDIMAGE);
  if(rv == -1)
    return print_cdimage_open_fail(path_);

  return 0;
}

static
void
game_info_path_free(void)
{
  if(g_GAME_INFO_PATH == NULL)
    return;

  free(g_GAME_INFO_PATH);
  g_GAME_INFO_PATH = NULL;
}

static
void
game_info_path_save(const struct retro_game_info *info_)
{
  size_t len;

  game_info_path_free();

  if((info_ == NULL) || (info_->path == NULL))
    return;

  g_GAME_INFO_PATH = strdup(info_->path);
}

static
void
game_info_path_save_path(const char *path_)
{
  game_info_path_free();

  if(path_ == NULL)
    return;

  g_GAME_INFO_PATH = strdup(path_);
}

static
const
char*
game_info_path_get(void)
{
  return g_GAME_INFO_PATH;
}

static
int
cdimage_ode_launch(const char *path_)
{
  cdimage_t next;
  int rv;

  memset(&next,0,sizeof(next));
  rv = retro_cdimage_open(path_,&next);
  if(rv == -1)
    {
      retro_log_printf_cb(RETRO_LOG_ERROR,
                          "[Opera]: ODE launch failed opening image - %s\n",
                          path_);
      return -1;
    }

  opera_lr_nvram_save(game_info_path_get(),
                      g_OPTS.nvram_shared,
                      g_OPTS.nvram_version);

  ode_root_set_for_path(path_);

  retro_cdimage_close(&CDIMAGE);
  CDIMAGE = next;
  cdimage_set_sector(0);
  game_info_path_save_path(path_);
  /* The drive now holds an image the disc list does not name: a later
   * insert at the old index must reopen instead of restoring it. */
  g_DISK_MEDIA_LOADED = false;
  g_DISK_MEDIA_PATH[0] = 0;
  g_RESET_PENDING = false;

  retro_log_printf_cb(RETRO_LOG_INFO,
                      "[Opera]: ODE launched image - %s\n",
                      path_);
  return 0;
}

/*
 * Stateful media swap: replace the backing CD image WITHOUT resetting the
 * core. CPU/RAM/VRAM/NVRAM and other emulation state are preserved; only
 * CD-ROM media state (TOC, sector position, FIFO, caches) is refreshed.
 * Returns 0 on success, -1 on failure (current media/state preserved).
 */
static
int
media_swap_stateful(const char *path_)
{
  cdimage_t next;
  int rv;

  if(path_ == NULL)
    return -1;

  memset(&next,0,sizeof(next));
  rv = retro_cdimage_open(path_,&next);
  if(rv == -1)
    {
      retro_log_printf_cb(RETRO_LOG_ERROR,
                          "[Opera]: stateful swap failed opening image - %s\n",
                          path_);
      return -1;
    }

  /* Preserve outgoing disc NVRAM, mirroring cdimage_ode_launch. */
  opera_lr_nvram_save(game_info_path_get(),
                      g_OPTS.nvram_shared,
                      g_OPTS.nvram_version);

  /* Drop the old backing image only after the new one opened successfully. */
  retro_cdimage_close(&CDIMAGE);
  CDIMAGE = next;
  cdimage_set_sector(0);

  /* The NVRAM identity stays the content's: a multi-disc game keeps one
   * save across its discs. Only the media path moves. */
  ode_root_set_for_path(path_);

  opera_cdrom_media_load(opera_cdrom_device_get());

  retro_log_printf_cb(RETRO_LOG_INFO,
                      "[Opera]: stateful swapped image - %s\n",
                      path_);
  return 0;
}

static
bool
disk_set_eject_state(bool ejected_)
{
  if(ejected_ == g_DISK_EJECTED)
    return true;

  if(!g_DISK_CONTENT_LOADED)
    return false;

  if(ejected_)
    {
      /* Only the frontend tray state changes: the media is left alone
       * until an insert is confirmed, so opening and closing on the same
       * disc does not disturb the running game. */
      g_DISK_EJECTED = true;
      return true;
    }

  if(g_DISK_INDEX < g_DISK_COUNT)
    {
      /* An empty slot is not a disc: leave the tray open rather than
       * trying to open an empty path. */
      if(g_DISK_PATHS[g_DISK_INDEX][0] == 0)
        return false;

      /* Compare the media itself, not just the index: a duplicate entry
       * of the disc already in the drive is not a disc change.  Keep the
       * record on the selected entry, so removing the other duplicate
       * later does not lose track of the media. */
      if(g_DISK_MEDIA_LOADED
         && (strcmp(g_DISK_MEDIA_PATH, g_DISK_PATHS[g_DISK_INDEX]) == 0))
        g_DISK_MEDIA_INDEX = g_DISK_INDEX;
      else
        {
          if(media_swap_stateful(g_DISK_PATHS[g_DISK_INDEX]) != 0)
            {
              g_DISK_EJECTED = true;
              return false;
            }
          g_DISK_MEDIA_INDEX  = g_DISK_INDEX;
          g_DISK_MEDIA_LOADED = true;
          strlcpy(g_DISK_MEDIA_PATH, g_DISK_PATHS[g_DISK_INDEX],
                  sizeof(g_DISK_MEDIA_PATH));
          /* A different disc is in the console: the 3DO restarts from it. */
          g_RESET_PENDING = true;
        }
    }
  else
    {
      /* The frontend closed the tray with no disc selected.  Eject
       * unconditionally: a removed image may already have cleared the
       * media record while the drive still held the disc. */
      opera_cdrom_media_eject(opera_cdrom_device_get());
      g_DISK_MEDIA_LOADED = false;
      g_DISK_MEDIA_PATH[0] = 0;
    }

  g_DISK_EJECTED = false;
  return true;
}

static
bool
disk_get_eject_state(void)
{
  return g_DISK_EJECTED;
}

static
unsigned
disk_get_image_index(void)
{
  return g_DISK_INDEX;
}

static
bool
disk_set_image_index(unsigned index_)
{
  if(!g_DISK_EJECTED)
    return false;

  /* An index past the list is the frontend saying no disc is inserted:
   * the tray is open, so there is nothing else to do. */
  if(index_ >= g_DISK_COUNT)
    {
      g_DISK_INDEX = index_;
      return true;
    }

  if(g_DISK_PATHS[index_][0] == 0)
    return false;

  g_DISK_INDEX = index_;
  return true;
}

static
unsigned
disk_get_num_images(void)
{
  return g_DISK_COUNT;
}

static
bool
disk_replace_image_index(unsigned index_, const struct retro_game_info *info_)
{
  unsigned i;

  if(!g_DISK_EJECTED || index_ >= DISK_MAX)
    return false;

  if(info_ == NULL)
    {
      /* Remove the entry and shift the rest down, as the frontend's own
       * list does. */
      if(index_ >= g_DISK_COUNT)
        return false;
      for(i = index_; i + 1 < g_DISK_COUNT; i++)
        {
          strlcpy(g_DISK_PATHS[i], g_DISK_PATHS[i + 1], PATH_MAX_LENGTH);
          strlcpy(g_DISK_LABELS[i], g_DISK_LABELS[i + 1], sizeof(g_DISK_LABELS[i]));
        }
      g_DISK_COUNT--;
      g_DISK_PATHS[g_DISK_COUNT][0] = 0;
      g_DISK_LABELS[g_DISK_COUNT][0] = 0;
      if(g_DISK_MEDIA_LOADED)
        {
          if(g_DISK_MEDIA_INDEX == index_)
            {
              /* Another entry may name the same media: keep the record on
               * it instead of forgetting the disc in the drive. */
              unsigned dup = g_DISK_COUNT;
              for(i = 0; i < g_DISK_COUNT; i++)
                if(strcmp(g_DISK_PATHS[i], g_DISK_MEDIA_PATH) == 0)
                  {
                    dup = i;
                    break;
                  }
              if(dup < g_DISK_COUNT)
                g_DISK_MEDIA_INDEX = dup;
              else
                {
                  g_DISK_MEDIA_LOADED = false;
                  g_DISK_MEDIA_PATH[0] = 0;
                }
            }
          else if(g_DISK_MEDIA_INDEX > index_)
            g_DISK_MEDIA_INDEX--;
        }
      if(g_DISK_INDEX > index_)
        g_DISK_INDEX--;
      else if(g_DISK_INDEX >= g_DISK_COUNT)
        g_DISK_INDEX = g_DISK_COUNT;
      return true;
    }

  if(info_->path == NULL)
    return false;
  if(strlen(info_->path) >= PATH_MAX_LENGTH)
    {
      retro_log_printf_cb(RETRO_LOG_ERROR,
                          "[Opera]: disc path too long - %s\n", info_->path);
      return false;
    }
  if(index_ >= g_DISK_COUNT)
    {
      for(i = g_DISK_COUNT; i <= index_; i++)
        {
          g_DISK_PATHS[i][0] = 0;
          g_DISK_LABELS[i][0] = 0;
        }
      g_DISK_COUNT = index_ + 1;
    }
  strlcpy(g_DISK_PATHS[index_], info_->path, PATH_MAX_LENGTH);
  g_DISK_LABELS[index_][0] = 0;
  /* The path in the drive is no longer this entry's (unless the same path
   * was put back): a later insert at this index has to open the image. */
  if(g_DISK_MEDIA_LOADED && g_DISK_MEDIA_INDEX == index_
     && (strcmp(info_->path, g_DISK_MEDIA_PATH) != 0))
    {
      g_DISK_MEDIA_LOADED = false;
      g_DISK_MEDIA_PATH[0] = 0;
    }
  return true;
}

static
bool
disk_add_image_index(void)
{
  bool no_disc;

  if(g_DISK_COUNT >= DISK_MAX)
    return false;
  /* Adding a slot must not turn "no disc" into "the new empty slot". */
  no_disc = (g_DISK_INDEX >= g_DISK_COUNT);
  g_DISK_PATHS[g_DISK_COUNT][0] = 0;
  g_DISK_LABELS[g_DISK_COUNT][0] = 0;
  g_DISK_COUNT++;
  if(no_disc)
    g_DISK_INDEX = g_DISK_COUNT;
  return true;
}

static
bool
disk_get_image_path(unsigned index_, char *path_, size_t len_)
{
  if(index_ >= g_DISK_COUNT || path_ == NULL || len_ == 0
     || g_DISK_PATHS[index_][0] == 0)
    return false;
  /* Never hand back a shortened path as if it were the image's: the
   * frontend persists it and would later open the wrong file. */
  if(strlen(g_DISK_PATHS[index_]) >= len_)
    {
      path_[0] = 0;
      return false;
    }
  strlcpy(path_, g_DISK_PATHS[index_], len_);
  return true;
}

static
bool
disk_get_image_label(unsigned index_, char *label_, size_t len_)
{
  const char *base;

  if(index_ >= g_DISK_COUNT || label_ == NULL || len_ == 0
     || g_DISK_PATHS[index_][0] == 0)
    return false;

  /* The label is the file name without its extension, made once and
   * dropped whenever the path changes. */
  if(g_DISK_LABELS[index_][0] == 0)
    {
      base = path_basename(g_DISK_PATHS[index_]);
      if(base == NULL)
        return false;
      strlcpy(g_DISK_LABELS[index_], base, sizeof(g_DISK_LABELS[index_]));
      path_remove_extension(g_DISK_LABELS[index_]);
    }

  strlcpy(label_, g_DISK_LABELS[index_], len_);
  return true;
}

static
bool
disk_set_initial_image(unsigned index_, const char *path_)
{
  if(index_ >= DISK_MAX || path_ == NULL || path_[0] == 0)
    return false;
  if(strlen(path_) >= sizeof(g_DISK_PENDING_PATH))
    {
      retro_log_printf_cb(RETRO_LOG_WARN,
                          "[Opera]: initial disc path too long, ignored - %s\n",
                          path_);
      return false;
    }

  /* The image list does not exist yet: remember the choice and let
   * retro_load_game validate it against the list it builds. Nothing is
   * stored until the arguments are known to be valid. */
  g_DISK_PENDING_INDEX = index_;
  strlcpy(g_DISK_PENDING_PATH, path_, sizeof(g_DISK_PENDING_PATH));
  g_DISK_PENDING_VALID = true;
  return true;
}

static
void
disk_pending_clear(void)
{
  g_DISK_PENDING_VALID = false;
  g_DISK_PENDING_PATH[0] = 0;
}

static
void
disk_state_reset(void)
{
  g_DISK_COUNT        = 0;
  g_DISK_INDEX        = 0;
  g_DISK_EJECTED      = false;
  g_DISK_MEDIA_LOADED = false;
  g_DISK_MEDIA_INDEX  = 0;
  g_DISK_MEDIA_PATH[0] = 0;
  g_DISK_CONTENT_LOADED = false;
  g_RESET_PENDING = false;
  memset(g_DISK_PATHS, 0, sizeof(g_DISK_PATHS));
  memset(g_DISK_LABELS, 0, sizeof(g_DISK_LABELS));
}

static
void
disk_control_register(void)
{
  memset(&g_DISK_CB, 0, sizeof(g_DISK_CB));
  g_DISK_CB.set_eject_state     = disk_set_eject_state;
  g_DISK_CB.get_eject_state     = disk_get_eject_state;
  g_DISK_CB.get_image_index     = disk_get_image_index;
  g_DISK_CB.set_image_index     = disk_set_image_index;
  g_DISK_CB.get_num_images      = disk_get_num_images;
  g_DISK_CB.replace_image_index = disk_replace_image_index;
  g_DISK_CB.add_image_index     = disk_add_image_index;
  g_DISK_CB.set_initial_image   = disk_set_initial_image;
  g_DISK_CB.get_image_path      = disk_get_image_path;
  g_DISK_CB.get_image_label     = disk_get_image_label;

  if(!retro_environment_cb(RETRO_ENVIRONMENT_SET_DISK_CONTROL_EXT_INTERFACE,
                           &g_DISK_CB))
    {
      /* Older frontends know only the basic interface: offer it too,
       * without the initial-image/path/label calls. */
      memset(&g_DISK_BASIC_CB, 0, sizeof(g_DISK_BASIC_CB));
      g_DISK_BASIC_CB.set_eject_state     = disk_set_eject_state;
      g_DISK_BASIC_CB.get_eject_state     = disk_get_eject_state;
      g_DISK_BASIC_CB.get_image_index     = disk_get_image_index;
      g_DISK_BASIC_CB.set_image_index     = disk_set_image_index;
      g_DISK_BASIC_CB.get_num_images      = disk_get_num_images;
      g_DISK_BASIC_CB.replace_image_index = disk_replace_image_index;
      g_DISK_BASIC_CB.add_image_index     = disk_add_image_index;
      retro_environment_cb(RETRO_ENVIRONMENT_SET_DISK_CONTROL_INTERFACE,
                           &g_DISK_BASIC_CB);
    }
}

static
void
ode_root_set_for_path(const char *path_)
{
  char root[PATH_MAX_LENGTH];

  if(path_ == NULL)
    {
      opera_cdrom_ode_set_root(NULL);
      return;
    }

  strncpy(root, path_, sizeof(root) - 1);
  root[sizeof(root) - 1] = 0;
  path_basedir(root);

  opera_cdrom_ode_set_root(root);
}

/*
 * An M3U playlist names the images of a multi-disc game, one path per
 * line, relative to the playlist unless absolute, with '#' comments.
 * RetroArch hands a need_fullpath core the playlist itself, so the core
 * registers the images and loads the first one. A listed file that is
 * gone is skipped with a warning: one stale entry must not make the
 * remaining discs unusable. The NVRAM identity stays the content's path
 * (the playlist for a multi-disc game), so swapping discs does not move
 * the save file.
 */
static
bool
content_path_is_m3u(const char *path_)
{
  const char *ext;

  if(path_ == NULL)
    return false;

  ext = path_get_extension(path_);
  return (ext != NULL) && string_is_equal_noncase(ext, "m3u");
}

static
bool
content_path_is_usable(const char *path_)
{
  RFILE *f;

  if((path_ == NULL) || path_is_directory(path_))
    return false;
  f = filestream_open(path_,
                      RETRO_VFS_FILE_ACCESS_READ,
                      RETRO_VFS_FILE_ACCESS_HINT_NONE);
  if(f == NULL)
    return false;
  filestream_close(f);
  return true;
}

static
int
content_m3u_load(const char *m3u_path_)
{
  RFILE *f;
  char m3u_dir[PATH_MAX_LENGTH];
  char *line;
  bool first = true;
  bool truncated = false;
  unsigned count = 0;

  if(strlen(m3u_path_) >= sizeof(m3u_dir))
    {
      retro_log_printf_cb(RETRO_LOG_ERROR,
                          "[Opera]: playlist path too long - %s\n", m3u_path_);
      return -1;
    }
  strlcpy(m3u_dir, m3u_path_, sizeof(m3u_dir));
  path_basedir(m3u_dir);

  f = filestream_open(m3u_path_,
                      RETRO_VFS_FILE_ACCESS_READ,
                      RETRO_VFS_FILE_ACCESS_HINT_NONE);
  if(f == NULL)
    {
      retro_log_printf_cb(RETRO_LOG_ERROR,
                          "[Opera]: cannot read playlist - %s\n", m3u_path_);
      return -1;
    }

  /* getline() grows with the line: a long entry is never split into a
   * second, bogus disc. */
  while((line = filestream_getline(f)) != NULL)
    {
      char  *p = line;
      char   path[PATH_MAX_LENGTH];
      size_t len;

      /* A UTF-8 BOM before the first entry is not part of the path. */
      if(   first
         && ((unsigned char)p[0] == 0xEF)
         && ((unsigned char)p[1] == 0xBB)
         && ((unsigned char)p[2] == 0xBF))
        p += 3;
      first = false;

      len = strlen(p);
      while((len > 0) && (isspace((unsigned char)p[len - 1]) != 0))
        p[--len] = 0;
      while(isspace((unsigned char)*p) != 0)
        p++;

      if((*p == 0) || (*p == '#'))
        {
          free(line);
          continue;
        }

      if(count >= DISK_MAX)
        {
          truncated = true;
          free(line);
          break;
        }

      if(path_is_absolute(p))
        {
          if(strlen(p) >= sizeof(path))
            {
              retro_log_printf_cb(RETRO_LOG_WARN,
                                  "[Opera]: playlist entry too long, skipped - %s\n",
                                  p);
              free(line);
              continue;
            }
          strlcpy(path, p, sizeof(path));
        }
      else if(fill_pathname_join(path, m3u_dir, p, sizeof(path)) >= sizeof(path))
        {
          retro_log_printf_cb(RETRO_LOG_WARN,
                              "[Opera]: playlist entry too long, skipped - %s\n",
                              p);
          free(line);
          continue;
        }

      if(!content_path_is_usable(path))
        {
          retro_log_printf_cb(RETRO_LOG_WARN,
                              "[Opera]: playlist entry missing or a directory, skipped - %s\n",
                              path);
          free(line);
          continue;
        }

      strlcpy(g_DISK_PATHS[count], path, PATH_MAX_LENGTH);
      count++;
      free(line);
    }

  filestream_close(f);

  if(truncated)
    retro_log_printf_cb(RETRO_LOG_WARN,
                        "[Opera]: playlist has more than %d images, the rest is ignored\n",
                        DISK_MAX);

  if(count == 0)
    {
      retro_log_printf_cb(RETRO_LOG_ERROR,
                          "[Opera]: playlist has no usable image - %s\n",
                          m3u_path_);
      return -1;
    }

  g_DISK_COUNT = count;
  return 0;
}

static
bool
_init_core(void)
{
  if((opera_lr_opts_process() & OPERA_LR_OPTS_CHANGE_ERROR) == 0)
    {
      if(opera_3do_init(libopera_callback) == 0)
        return true;

      retro_log_printf_cb(RETRO_LOG_ERROR,"[Opera]: unable to initialize core\n");
    }

  opera_lr_opts_reset();
  return false;
}


bool
retro_load_game(const struct retro_game_info *info_)
{
  int rv;
  const char *content_path;
  const char *identity_path;

  content_runtime_reset();
  disk_state_reset();

  /* Build the image list: one image for plain content, every entry of
   * an M3U playlist otherwise. */
  content_path = (info_ != NULL) ? info_->path : NULL;
  /* NVRAM belongs to the content: the playlist for a multi-disc game,
   * so choosing another disc does not move the save file. */
  identity_path = content_path;
  if(content_path_is_m3u(content_path))
    {
      if(content_m3u_load(content_path) != 0)
        {
          disk_pending_clear();
          return false;
        }
      content_path = g_DISK_PATHS[0];
    }
  else if(content_path != NULL)
    {
      if(strlen(content_path) >= PATH_MAX_LENGTH)
        {
          retro_log_printf_cb(RETRO_LOG_ERROR,
                              "[Opera]: content path too long - %s\n",
                              content_path);
          disk_pending_clear();
          return false;
        }
      g_DISK_COUNT = 1;
      strlcpy(g_DISK_PATHS[0], content_path, PATH_MAX_LENGTH);
    }

  /* The frontend may have asked for a disc before the list existed. Use
   * it only when the playlist still matches, else start from disc 1. */
  if(g_DISK_PENDING_VALID)
    {
      if(   (g_DISK_PENDING_INDEX < g_DISK_COUNT)
         && (strcmp(g_DISK_PENDING_PATH, g_DISK_PATHS[g_DISK_PENDING_INDEX]) == 0))
        {
          g_DISK_INDEX = g_DISK_PENDING_INDEX;
          content_path = g_DISK_PATHS[g_DISK_INDEX];
        }
      else
        retro_log_printf_cb(RETRO_LOG_WARN,
                            "[Opera]: initial disc %u does not match the playlist, using disc 1\n",
                            g_DISK_PENDING_INDEX + 1);
      disk_pending_clear();
    }

  rv = open_cdimage_path(content_path);
  if(rv == -1)
    {
      disk_state_reset();
      disk_pending_clear();
      return false;
    }

  game_info_path_save_path(identity_path);

  ode_root_set_for_path(content_path);

  /* Re-register for this content: the frontend may have cleared the
   * interface on the previous unload. The early registration in
   * retro_set_environment() is what lets set_initial_image() arrive. */
  disk_control_register();

  if(!_init_core())
    {
      content_runtime_reset();
      retro_cdimage_close(&CDIMAGE);
      game_info_path_free();
      disk_state_reset();
      disk_pending_clear();
      return false;
    }

  cdimage_set_sector(0);

  rv = set_pixel_format();
  if(rv < 0)
    {
      content_runtime_reset();
      retro_cdimage_close(&CDIMAGE);
      game_info_path_free();
      opera_3do_destroy();
      opera_mem_destroy();
      opera_lr_opts_reset();
      disk_state_reset();
      disk_pending_clear();
      return false;
    }

  opera_lr_nvram_load(game_info_path_get(),
                      g_OPTS.nvram_shared,
                      g_OPTS.nvram_version);

  g_DISK_CONTENT_LOADED = true;
  g_DISK_MEDIA_INDEX    = g_DISK_INDEX;
  g_DISK_MEDIA_LOADED   = true;
  if(content_path != NULL)
    strlcpy(g_DISK_MEDIA_PATH, content_path, sizeof(g_DISK_MEDIA_PATH));
  else
    g_DISK_MEDIA_PATH[0] = 0;
  g_RESET_PENDING       = false;

  return true;
}

bool
retro_load_game_special(unsigned                      game_type_,
                        const struct retro_game_info *info_,
                        size_t                        num_info_)
{
  return false;
}

void
retro_unload_game(void)
{
  opera_lr_nvram_save(game_info_path_get(),
                      g_OPTS.nvram_shared,
                      g_OPTS.nvram_version);
  game_info_path_free();

  opera_3do_destroy();
  opera_mem_destroy();

  content_runtime_reset();
  retro_cdimage_close(&CDIMAGE);

  opera_lr_opts_reset();

  disk_state_reset();
  disk_pending_clear();
}

static
void
get_system_geometry(struct retro_game_geometry *geometry_)
{
  geometry_->base_width   = (opera_region_width()  << g_OPTS.high_resolution);
  geometry_->base_height  = (opera_region_height() << g_OPTS.high_resolution);
  geometry_->max_width    = (opera_region_max_width()  * 2);
  geometry_->max_height   = (opera_region_max_height() * 2);
  geometry_->aspect_ratio = 4.0 / 3.0;
}

static
void
get_system_av_info(struct retro_system_av_info *info_)
{
  memset(info_,0,sizeof(*info_));

  info_->timing.fps         = opera_region_refresh_rate();
  info_->timing.sample_rate = 44100;
  get_system_geometry(&info_->geometry);
}

void
retro_get_system_av_info(struct retro_system_av_info *info_)
{
  get_system_av_info(info_);
}

static
void
set_system_av_info(void)
{
  struct retro_system_av_info info;

  get_system_av_info(&info);
  retro_environment_cb(RETRO_ENVIRONMENT_SET_SYSTEM_AV_INFO,&info);
}

static
void
set_system_geometry(void)
{
  struct retro_game_geometry geometry;

  get_system_geometry(&geometry);
  retro_environment_cb(RETRO_ENVIRONMENT_SET_GEOMETRY,&geometry);
}

unsigned
retro_get_region(void)
{
  switch(opera_region_get())
    {
    case OPERA_REGION_PAL1:
    case OPERA_REGION_PAL2:
      return RETRO_REGION_PAL;
    case OPERA_REGION_NTSC:
    default:
      break;
    }

  return RETRO_REGION_NTSC;
}

unsigned
retro_api_version(void)
{
  return RETRO_API_VERSION;
}

void*
retro_get_memory_data(unsigned id_)
{
  switch(id_)
    {
    case RETRO_MEMORY_SAVE_RAM:
      return NULL;
    case RETRO_MEMORY_SYSTEM_RAM:
      return DRAM;
    case RETRO_MEMORY_VIDEO_RAM:
      return VRAM;
    }

  return NULL;
}

size_t
retro_get_memory_size(unsigned id_)
{
  switch(id_)
    {
    case RETRO_MEMORY_SAVE_RAM:
      return 0;
    case RETRO_MEMORY_SYSTEM_RAM:
      return DRAM_SIZE;
    case RETRO_MEMORY_VIDEO_RAM:
      return VRAM_SIZE;
    }

  return 0;
}

void
retro_init(void)
{
  bool fixed_random_seed;

  struct retro_log_callback log;
  uint32_t random_seed;
  unsigned level;
  uint64_t serialization_quirks;

  /* The documented place for the disk interface; retro_set_environment()
   * registers it earlier too, so set_initial_image() can arrive. */
  disk_control_register();

  level = 5;
  serialization_quirks = (RETRO_SERIALIZATION_QUIRK_ENDIAN_DEPENDENT |
                          RETRO_SERIALIZATION_QUIRK_PLATFORM_DEPENDENT);

  if(retro_environment_cb(RETRO_ENVIRONMENT_GET_LOG_INTERFACE,&log))
    {
      opera_lr_callbacks_set_log_printf(log.log);
      opera_log_set_func(log.log);
    }

  retro_environment_cb(RETRO_ENVIRONMENT_SET_PERFORMANCE_LEVEL,&level);
  retro_environment_cb(RETRO_ENVIRONMENT_SET_SERIALIZATION_QUIRKS,&serialization_quirks);

  opera_cdrom_set_callbacks(cdimage_get_size,
                            cdimage_set_sector,
                            cdimage_read_sector,
                            cdimage_get_toc);
  opera_cdrom_ode_set_launch_callback(cdimage_ode_launch);

  fixed_random_seed = opera_lr_opts_get_random_seed(&random_seed);
  if(!fixed_random_seed)
    random_seed = (uint32_t)time(NULL);

  prng16_seed(random_seed);
  prng32_seed(random_seed);

  retro_log_printf_cb(RETRO_LOG_INFO,
                      "[Opera]: random seed 0x%08X (%s)\n",
                      (unsigned)random_seed,
                      fixed_random_seed ? "fixed" : "time-based");
}

void
retro_deinit(void)
{
  game_info_path_free();
  disk_state_reset();
  disk_pending_clear();
}

static
void
retro_reset_core(retro_reset_flags_t flags_)
{
  if(flags_ & RETRO_RESET_FLAG_SAVE_NVRAM)
    opera_lr_nvram_save(game_info_path_get(),
                        g_OPTS.nvram_shared,
                        g_OPTS.nvram_version);

  opera_3do_destroy();
  opera_lr_opts_reset();

  if(!_init_core())
    {
      retro_environment_cb(RETRO_ENVIRONMENT_SHUTDOWN,NULL);
      return;
    }

  cdimage_set_sector(0);

  opera_lr_nvram_load(game_info_path_get(),
                      g_OPTS.nvram_shared,
                      g_OPTS.nvram_version);
}

void
retro_reset(void)
{
  /* An explicit reset also satisfies a pending disc-change reset. */
  g_RESET_PENDING = false;
  retro_reset_core(RETRO_RESET_FLAG_SAVE_NVRAM);
}

static
bool
ode_reset_if_requested(void)
{
  if(!opera_cdrom_ode_consume_restart_request())
    return false;

  retro_log_printf_cb(RETRO_LOG_INFO,
                      "[Opera]: ODE media launch requested core reset\n");
  /* cdimage_ode_launch already saved NVRAM before switching game paths. */
  g_RESET_PENDING = false;
  retro_reset_core(RETRO_RESET_FLAG_NONE);
  return true;
}

/* A different disc was latched by the Disk Control insert.  The reset runs
 * here, between frames, not inside the disk callback: one reset per change,
 * and none after a failed insert (the flag is only set on success). */
static
bool
disc_reset_if_requested(void)
{
  if(!g_RESET_PENDING)
    return false;

  g_RESET_PENDING = false;
  retro_log_printf_cb(RETRO_LOG_INFO,
                      "[Opera]: resetting after disc change\n");
  /* Saves the NVRAM in memory to the content's file, then loads it back
   * after the fresh boot, so the save identity and contents stay. */
  retro_reset_core(RETRO_RESET_FLAG_SAVE_NVRAM);
  return true;
}

static
bool
variable_updated()
{
  bool updated;

  updated = false;
  if(!retro_environment_cb(RETRO_ENVIRONMENT_GET_VARIABLE_UPDATE,&updated))
    return false;
  return updated;
}

static
void
process_opts_if_updated()
{
  uint32_t changes;

  if(!variable_updated())
    return;

  changes = opera_lr_opts_process();
  if(changes & OPERA_LR_OPTS_CHANGE_ERROR)
    return;

  if(changes & OPERA_LR_OPTS_CHANGE_TIMING)
    set_system_av_info();
  else if(changes & OPERA_LR_OPTS_CHANGE_GEOMETRY)
    set_system_geometry();
}

static
void
draw_crosshairs_if_enabled()
{
  if(g_OPTS.hide_lightgun_crosshairs)
    return;

  lr_input_crosshairs_draw(g_OPTS.video_buffer,
                           g_OPTS.video_width,
                           g_OPTS.video_height);
}

void
retro_run(void)
{
  if(!g_OPTS.initialized_opera)
    return;

  if(ode_reset_if_requested())
    return;

  if(disc_reset_if_requested())
    return;

  process_opts_if_updated();

  lr_input_update(g_OPTS.active_devices);

  opera_3do_process_frame();
  if(ode_reset_if_requested())
    return;

  draw_crosshairs_if_enabled();

  opera_lr_dsp_upload();

  retro_video_refresh_cb(g_OPTS.video_buffer,
                         g_OPTS.video_width,
                         g_OPTS.video_height,
                         g_OPTS.video_width << g_OPTS.video_pitch_shift);
}

#ifdef OPERA_TEST_HOOKS
/*
 * Test-only entry points, built with -DOPERA_TEST_HOOKS and linked without
 * link.T's export filter. They let an integration test read through the
 * CD-ROM device the product's own disk control swapped; they do not change
 * the swap path or any emulation state.
 */
int
opera_test_read_cd_sector(uint32_t lba_, void *buf_, uint32_t capacity_, uint32_t *len_)
{
  cdrom_device_t *cd = opera_cdrom_device_get();
  uint32_t lba150;
  uint32_t n;
  unsigned i;

  if((cd == NULL) || (buf_ == NULL) || (len_ == NULL))
    return -2;
  *len_ = 0;

  lba150 = lba_ + 150;
  opera_cdrom_send_cmd(cd,CDROM_CMD_READ_DATA);
  opera_cdrom_send_cmd(cd,(uint8_t)(lba150 / 4500));
  opera_cdrom_send_cmd(cd,(uint8_t)((lba150 / 75) % 60));
  opera_cdrom_send_cmd(cd,(uint8_t)(lba150 % 75));
  opera_cdrom_send_cmd(cd,0);
  opera_cdrom_send_cmd(cd,0);
  opera_cdrom_send_cmd(cd,1);

  for(i = 0; i < 200000 && cd->data_len == 0; i++)
    {
      opera_clock_push_cycles(1000);
      opera_cdrom_update_fiq(cd);
    }

  if(cd->data_len == 0)
    return -1;

  n = (cd->data_len < cd->read_sector_size) ? cd->data_len : cd->read_sector_size;
  if(n > capacity_)
    {
      while(cd->data_len)
        opera_cdrom_fifo_get_data(cd);
      return -3;
    }
  memcpy(buf_,cd->data,n);
  *len_ = n;
  while(cd->data_len)
    opera_cdrom_fifo_get_data(cd);
  return 0;
}

int
opera_test_get_cd_toc(uint8_t *first_, uint8_t *last_, uint32_t *track2_)
{
  cdrom_device_t *cd = opera_cdrom_device_get();

  if((cd == NULL) || (first_ == NULL) || (last_ == NULL) || (track2_ == NULL))
    return -1;

  *first_ = cd->disc.track_first;
  *last_  = cd->disc.track_last;
  *track2_ = ((uint32_t)cd->disc.disc_toc[2].minutes << 16)
           | ((uint32_t)cd->disc.disc_toc[2].seconds << 8)
           |  (uint32_t)cd->disc.disc_toc[2].frames;
  return 0;
}
#endif
