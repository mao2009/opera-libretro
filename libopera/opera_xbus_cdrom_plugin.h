#ifndef LIBOPERA_XBUS_CDROM_PLUGIN_H_INCLUDED
#define LIBOPERA_XBUS_CDROM_PLUGIN_H_INCLUDED

#include "opera_cdrom.h"

void* xbus_cdrom_plugin(int proc_, void* data_);

/* Returns the process-global CD-ROM device (for stateful media swap). */
cdrom_device_t *opera_cdrom_device_get(void);

#endif /* LIBOPERA_XBUS_CDROM_PLUGIN_H_INCLUDED */
