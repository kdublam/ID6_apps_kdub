/* SPDX-License-Identifier: MIT */
/* The HUD Plus menu (plugin/HUDPlus.xml) and the files the plugin and the worker share. One place for both, so
 * tests/test_plugin.py can check the XML against them. */
#ifndef HUDPLUS_PLUGIN_IDS_H
#define HUDPLUS_PLUGIN_IDS_H

#define SLP_VERSION "1.0.9"

/* actions (raAction: handled by libHUDPlus.so; hmiAction: XML only) and models (raBoolModel) */
#define SLP_ACT_ENTRY 10   /* hmiAction -> state 100 */
#define SLP_ACT_ON 21      /* checkbox "HUD+ Enable" */
#define SLP_ACT_POINT 22   /* hmiAction -> state 200 ("Shift point") */
#define SLP_ACT_SPORT 23   /* checkbox "Only in SPORT and SPORT+" */
#define SLP_ACT_MANUAL 24  /* checkbox "Only in manual mode (M/S)" */
#define SLP_ACT_RPM0 31    /* 31..37: 5,000..6,500 rpm; 38..49: 2,000..4,750 rpm */
#define SLP_ACT_SCR_REV 25  /* "Rev band" selection on the HUD Style page */
#define SLP_ACT_SCR_TYRE 26 /* legacy screen action retained for older menu files */
#define SLP_ACT_SHIFT_INDICATOR 27
#define SLP_ACT_NIGHT 28
#define SLP_ACT_DISPLAY_TYPE 29 /* hmiAction -> state 400 */
#define SLP_ACT_SCR_MINIMAL 30
#define SLP_ACT_REV_MAX 50  /* hmiAction -> state 500 */
#define SLP_ACT_REV_MAX0 90 /* 90..94 in ascending order */
#define SLP_MODEL_SCR_REV 55
#define SLP_MODEL_SCR_TYRE 56
#define SLP_MODEL_ON 51
#define SLP_MODEL_SPORT 53
#define SLP_MODEL_MANUAL 54
#define SLP_MODEL_SHIFT_INDICATOR 57
#define SLP_MODEL_NIGHT 58
#define SLP_MODEL_RPM0 61  /* 61..79 in the same order as the shift-point actions */
#define SLP_RPM_N 19
#define SLP_RPM_FIRST 2000
#define SLP_RPM_ORIG_FIRST 5000
#define SLP_RPM_STEP 250
#define SLP_RPM_DEFAULT 5500
#define SLP_MODEL_REV_MAX0 95
#define SLP_REV_MAX_FIRST 4000
#define SLP_REV_MAX_STEP 1000
#define SLP_REV_MAX_N 5
#define SLP_REV_MAX_DEFAULT 8000
#define SLP_CAR_DAY_NIGHT 7
#define SLP_DAY_NIGHT_DAY 1
#define SLP_DAY_NIGHT_NIGHT 2

/* on the persistent partition, in the plugin's own folder (the switches survive a reboot) */
#define SLP_DIR "/var/opt/hmi/data/ID5/Plugins/HUDDeck"
#define SLP_F_ON "on"                /* exists: the shift indicator runs */
#define SLP_F_SHIFT_INDICATOR_OFF "shift-indicator-off"
#define SLP_F_NIGHT "night-mode"
#define SLP_F_MINIMAL_STYLE "minimal-style"
#define SLP_F_SPORT "sport-only"     /* exists: only in the sport modes of car-map */
#define SLP_F_MANUAL "manual-only"   /* exists: only in the manual gears of car-map */
#define SLP_F_RPM "shift-rpm"        /* the shift point, decimal */
#define SLP_F_REV_MAX "rev-max-rpm"   /* the last tick on the Rev band, decimal */
#define SLP_F_MAP "car-map"          /* which raw car values count: "mode35up 3 4", "gear 5 6" (filled in after a test) */
#define SLP_F_PENDING "boot_pending" /* boot guard */
#define SLP_F_STRIKES "boot_strikes"
#define SLP_F_DISABLED "disabled"    /* exists: the plugin does nothing (remove it to enable again) */
#define SLP_F_EVENTS "events.log"     /* rare events of the plugin and the worker (flash, ~32 KB at most) */
#define SLP_F_STARTS "starts"         /* iDrive starts with the plugin, counted */
#define SLP_F_WORKER "hudplus-worker.so" /* out/libhudplus.so (a name the HMI's plugin loader cannot mix up) */

/* in RAM (/dev/shmem: gone at a reboot) */
#define SLP_CAR "/dev/shmem/huddeck-car" /* car data: mode, mode35up, gear, shift, nav, pwf, speed, daynight */
#define SLP_PID "/dev/shmem/hudplus.pid"     /* the worker's pid */
#define SLP_ASIDE "/dev/shmem/hudplus-aside" /* exists while the worker leaves the HUD to another client */
#define SLP_PLOG "/dev/shmem/hudplus-plugin.log"
#define SLP_WLOG "/dev/shmem/hudplus.log"

static inline int slp_rev_max(int rpm)
{
    return rpm >= SLP_REV_MAX_FIRST && rpm <= SLP_REV_MAX_DEFAULT && rpm % SLP_REV_MAX_STEP == 0
        ? rpm : SLP_REV_MAX_DEFAULT;
}

#endif
