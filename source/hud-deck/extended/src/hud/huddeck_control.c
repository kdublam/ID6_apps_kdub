#define _POSIX_C_SOURCE 200809L
#include "huddeck_control.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static hud_cam cameras[HUD_CAM_MAX];
static int camera_count;
static hud_cam_track tracker;
static int last_kind, last_limit, last_dist = -10000, last_range, last_orange;
static int mode, mode35, gear, shift, nav, pwf, speed, daynight, coolant, oil;

static void save(const char *name,const char *value)
{
    char path[256],temp[260];
    FILE *f;
    snprintf(path,sizeof path,"%s/%s",HUD_APP_DIR,name);
    if(!value){unlink(path);return;}
    snprintf(temp,sizeof temp,"%s.new",path);
    if(!(f=fopen(temp,"w"))) return;
    fputs(value,f);
    if(fclose(f)==0) rename(temp,path); else unlink(temp);
}
static void number(const char *name,int n)
{
    char b[24];snprintf(b,sizeof b,"%d\n",n);save(name,b);
}
void huddeck_sync(const hud_settings *s)
{
    static const char *const units[]={"bar\n","psi\n","kpa\n"};
    save("on",(s->sport_bar||s->cameras)?"1\n":NULL);
    save("huddeck-camera-only",s->sport_bar?NULL:"1\n");
    save("sport-only",s->always?NULL:"1\n");
    save("minimal-style",NULL);
    number("hud-style",1);
    save("shift-indicator-off",s->shift_light?NULL:"1\n");
    save("night-mode","1\n");
    save("sport-hud","1\n");
    save("sport-layout","b\n");
    save("sport-style","m\n");
    save("sport-tyres","off\n");
    save("sport-temps","off\n");
    save("sport-gear-est","0\n");
    save("sport-tx","1\n");
    save("sport-tyre-unit",units[s->tyre_unit]);
    number("sport-tyre-delay",s->tyre_delay);
    number("shift-rpm",s->blink_rpm);
    number("rev-max-rpm",s->rev_max);
}
void huddeck_load_country(int code)
{
    char path[256], line[160];
    FILE *f;
    camera_count=0;
    hud_cam_track_init(&tracker);
    hud_camera_path(path,sizeof path,HUD_APP_DIR,code);
    if(!(f=fopen(path,"r")))return;
    while(camera_count<HUD_CAM_MAX && fgets(line,sizeof line,f))
        camera_count+=hud_cams_parse(line,strlen(line),cameras+camera_count,HUD_CAM_MAX-camera_count);
    fclose(f);
}
void huddeck_camera_update(const hud_settings *s,const hud_cds_geo *geo,int valid)
{
    hud_geo_fix fix;
    int kind,limit,dist;
    FILE *f;
    fix.valid=valid&&geo->have_pos&&s->cameras;
    fix.lat_e6=geo->lat_e6;fix.lon_e6=geo->lon_e6;fix.heading=geo->heading;
    tracker.show_m=s->cam_dist;
    hud_cam_track_update(&tracker,cameras,camera_count,&fix);
    kind=tracker.active?tracker.kind:0;
    limit=tracker.active?tracker.limit:0;
    dist=tracker.active?tracker.dist_m/10*10:0;
    if(kind==last_kind&&limit==last_limit&&dist==last_dist&&s->cam_dist==last_range&&s->cam_orange==last_orange)return;
    last_kind=kind;last_limit=limit;last_dist=dist;last_range=s->cam_dist;last_orange=s->cam_orange;
    if(!(f=fopen("/dev/shmem/huddeck-camera.new","w")))return;
    fprintf(f,"%d %d %d %d %d\n",kind,limit,dist,s->cam_dist,s->cam_orange);
    if(fclose(f)==0)rename("/dev/shmem/huddeck-camera.new","/dev/shmem/huddeck-camera");
}
static void write_car(void)
{
    FILE *f=fopen("/dev/shmem/huddeck-car.new","w");
    if(!f)return;
    fprintf(f,"mode %d\nmode35up %d\ngear %d\nshift %d\nnav %d\npwf %d\nspeed %d\ndaynight %d\ncoolant %d\noil %d\n",mode,mode35,gear,shift,nav,pwf,speed,daynight,coolant,oil);
    if(fclose(f)==0)rename("/dev/shmem/huddeck-car.new","/dev/shmem/huddeck-car");
}
void huddeck_car_reset(void){
    mode=mode35=gear=shift=nav=pwf=speed=daynight=-1;coolant=oil=-999;
    write_car();
}
void huddeck_car_update(const char *name,const char *json,long n)
{
    const char *key=strrchr(name,'.');
    double value;
    if(key&&hud_cds_json_num(json,key+1,&value))n=(long)value;
    int *field=0;
    if(!strcmp(name,"driving.mode"))field=&mode;
    else if(!strcmp(name,"driving.mode35up"))field=&mode35;
    else if(!strcmp(name,"driving.gear"))field=&gear;
    else if(!strcmp(name,"driving.shiftIndicator"))field=&shift;
    else if(!strcmp(name,"navigation.guidanceStatus"))field=&nav;
    else if(!strcmp(name,"vehicle.statePWF"))field=&pwf;
    else if(!strcmp(name,"driving.speedActual"))field=&speed;
    else if(!strcmp(name,"vehicle.dayNightChangeOver"))field=&daynight;
    else if(!strcmp(name,"engine.temperature")){
        double d;
        int c=hud_cds_json_num(json,"engine",&d)?(int)d:-999;
        int o=hud_cds_json_num(json,"oil",&d)?(int)d:-999;
        if(c==coolant&&o==oil)return;
        coolant=c;oil=o;
    }else return;
    if(field){if(*field==n)return;*field=(int)n;}

    write_car();
}
