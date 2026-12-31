#ifndef SKY_ENTRY_H
#define SKY_ENTRY_H

#include "sky_config.h"

const char *sky_cage_version(void);
int sky_cage_armed(void);
int sky_cage_main(void);
SkyCfg *sky_cage_get_cfg(void);
SkyState *sky_cage_get_state(void);
const char *sky_dir_note(void);

#endif
