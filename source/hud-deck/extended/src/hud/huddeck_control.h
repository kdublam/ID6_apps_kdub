#ifndef HUDDECK_CONTROL_H
#define HUDDECK_CONTROL_H
#include "hud_app.h"
#include "hud_cam.h"
#include "hud_cds.h"

#ifdef __cplusplus
extern "C" {
#endif
void huddeck_sync(const hud_settings *s);
void huddeck_load_country(int code);
void huddeck_camera_update(const hud_settings *s,const hud_cds_geo *geo,int valid);
void huddeck_car_update(const char *property,const char *json,long number);
void huddeck_car_reset(void);
#ifdef __cplusplus
}
#endif
#endif
