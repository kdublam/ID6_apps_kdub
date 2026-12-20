// HUDDeck: My Vehicle -> HUDDeck. A thin shell around hud/hud_app.c (host-tested): the menu ticks write the
// settings file, and the plugin keeps the HUD worker (hud-sportbar-qnx, which starts the read-only ShiftDeck collector)
// running while something is ticked. Drawing and the engine reads run in those processes, never in HmiMain3D.
#include "plugin_factory.h"
#include "diagnostic_worker.h"
#include "companion_surface.h"
#include <spawn.h>
#include "diagnostic_gateway.h"
#include "gauge_core.h"
extern "C" {
#include "hud/hud_app.h"
#include "hud/hud_cds.h"
#include "hud/huddeck_control.h"
#include "drive_frame.h"
}
#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

namespace {
const unsigned kDataUpdateMessage = 0x40000003u;
const unsigned kPollKey = 0x48534252u;   // HSBR, private to this app
const unsigned kPollMs = 1000u;
const unsigned kRetryMs[] = {2000u, 5000u, 15000u, 60000u};
// HUDDeck.xml (23/53/153 were Navigation, now on the feature/nav branch: never reuse them)
const unsigned kStatusModel = 50u, kSportBarModel = 51u, kAlwaysModel = 52u, kCamerasModel = 55u, kCamOrangeModel = 56u;
const unsigned kSportBarAction = 21u, kAlwaysAction = 22u, kCamerasAction = 25u, kCamOrangeAction = 26u;
const unsigned kAlwaysComponent = 152u, kCamOrangeComponent = 156u, kCamDistComponent = 157u;
// the Shift point page (state 101): label 160 shows model 54, buttons 161-165 send actions 31-35 = 6200..6600 rpm
const unsigned kBlinkModel = 54u, kBlinkAction = 300u;
// the Warning distance page (state 102): label 170 shows model 57, buttons 171-173 send actions 41-43 = 300, 500, 800 m
const unsigned kCamDistModel = 57u, kCamDistAction = 41u;
// the App information page (state 103): labels 180/181 show the version (58) and the camera list's size and date (59)
const unsigned kVersionModel = 58u, kCamerasInfoModel = 59u;
const char kLog[] = "/tmp/hud-sportbar.log";
// CDS probe (hud_cds.h): armed by cds.txt; cds.guard exists from registering until kCdsGuardMs later, so a start that
// dies in the CDS calls leaves it behind and the next start skips CDS (delete cds.guard over SSH to retry).
const char kCdsConfig[] = HUD_APP_DIR "/cds.txt";
const char kCdsGuard[] = HUD_APP_DIR "/cds.guard";
const char kCdsLog[] = "/tmp/hud-cds.log";
const unsigned kCdsStartMs = 5000u, kCdsGuardMs = 30000u, kCdsMaxLines = 20000u, kGeoFreshMs = 2500u;
}

class HUDDeck;
// One per watched property: the delegate's object, so a value knows its property.
struct CdsSlot {
    HUDDeck* app;
    int index;
    bool onValue(const bmw::BasicString<unsigned short>& value);
};

class HUDDeck : public bmw::PluginApp {
    friend struct CdsSlot;
    CompanionSurface companion_;
    hud_settings set_;
    pid_t worker_;
    bool stopping_;
    unsigned generation_;
    int restarts_;
    uint64_t retry_at_;
    const char* conflict_;
    hud_cds_prop cds_[HUD_CDS_MAX];
    CdsSlot slot_[HUD_CDS_MAX];
    long cdsLast_[HUD_CDS_MAX];          // the last number per property, -1 none yet
    uint64_t cdsSentAt_[HUD_CDS_MAX];
    int ncds_, cdsSock_;
    hud_cds_geo geo_;                   // the car's position for the camera alert (kinds gps, heading)
    uint64_t geoSentAt_, geoAt_;   // geoAt_: the last real CDS GPS update
    bool cdsArmed_, cdsOn_, cdsGuard_;
    uint64_t cdsStartAt_, cdsGuardUntil_;
    unsigned cdsLines_;
    char status_[128];
    char gateway_[16];

    void postPoll() {
        bmw::Parcel data;
        data.writeUInt32(kPollKey);
        data.writeUInt32(generation_);
        bmw::Message message(kDataUpdateMessage, data);
        post(message, kPollMs);
    }
    void reap() {
        if (worker_ <= 0) return;
        pid_t ended = waitpid(worker_, 0, WNOHANG);
        if (ended == worker_ || (ended < 0 && errno == ECHILD && kill(worker_, 0) < 0 && errno == ESRCH)) {
            if (!stopping_) {   // it ended by itself: try again later, slower each time
                unsigned k = restarts_ < 3 ? restarts_ : 3;
                retry_at_ = bd_mono_ms() + kRetryMs[k];
                ++restarts_;
            }
            worker_ = -1;
            stopping_ = false;
        }
    }
    void stopWorker() {
        reap();
        if (worker_ > 0 && !stopping_) {
            kill(worker_, SIGTERM);   // the worker clears its picture on TERM
            stopping_ = true;
        }
    }
    void startWorker() {
        if (worker_ > 0 || !hud_app_wants_worker(&set_) || bd_mono_ms() < retry_at_) return;
        char buf[1024];
        const char* argv[HUD_APP_MAX_ARGS];
        int n=hud_app_worker_argv_country(set_.country,HUD_APP_DIR,gateway_,buf,sizeof buf,argv+2,HUD_APP_MAX_ARGS-2);
        if(n<0)return;
        argv[0]="/bin/sh";argv[1]=HUD_APP_DIR "/hud-auto.sh";
        worker_ = spawnLogged(argv, 0);

        if (worker_ <= 0) {
            worker_ = -1;
            retry_at_ = bd_mono_ms() + kRetryMs[3];
            ++restarts_;
        }
    }
    // Like diagnostic_worker.h's launch(), but stdout and stderr both go to the log (RAM, gone at sleep): the worker
    // reports on stderr, and launch() sends that to /dev/null (2026-11-18: the worker exited and nobody saw why).
    pid_t spawnLogged(const char* const* argv,const char* preload) {
        char library_path[] = "LD_LIBRARY_PATH=/opt/hmi/lib:/opt/hmi/otf:/boot/lib:/lib:/usr/lib:/opt/sys/lib:/opt/car/lib";
        char envpre[256];
        char path[]="PATH=/bin:/usr/bin:/sbin:/usr/sbin:/opt/sys/bin";
        char ip[]="DSI_IP_ADDRESS=160.48.199.254",aps[]="DSI_APS_PARTITION_NAME=interaction",mode[]="SL_MODE=service",dir[]="SL_DIR=" HUD_APP_DIR;
        char* environment[] = {library_path,path,ip,aps,mode,dir,0,0};
        if(preload){snprintf(envpre,sizeof envpre,"LD_PRELOAD=%s",preload);environment[6]=envpre;}
        int null = open("/dev/null", O_RDWR);
        int log = open(kLog, O_WRONLY | O_CREAT | O_APPEND, 0644);
        pid_t child = -1;
        if (null >= 0) {
            int out = log >= 0 ? log : null;
            int descriptors[] = {null, out, out};
            struct inheritance flags;
            memset(&flags, 0, sizeof flags);
            flags.flags = SPAWN_SETSIGDEF | SPAWN_SETSIGMASK;
            sigfillset(&flags.sigdefault);
            sigemptyset(&flags.sigmask);
            child = spawn(argv[0], 3, descriptors, &flags, const_cast<char* const*>(argv), environment);
        }
        if (log >= 0) close(log);
        if (null >= 0) close(null);
        return child;
    }
    void displayText(unsigned model, const char* value) {
        updateModel(model,bmw::BasicString<char>(value));
        companion_.update(model,value);
    }
    void displayToggle(unsigned model, bool enabled) {
        updateModel(model,enabled ? 1 : 0);
        companion_.update(model,enabled ? "1" : "0");
    }
    void showModels() {
        displayToggle(kSportBarModel,set_.sport_bar);
        displayToggle(kAlwaysModel,set_.always);
        displayToggle(kCamerasModel,set_.cameras);
        displayToggle(kCamOrangeModel,set_.cam_orange);
        char label[64];
        hud_app_blink_label(&set_, label, sizeof label);
        displayText(kBlinkModel,label);
        hud_app_cam_dist_label(&set_, label, sizeof label);
        displayText(kCamDistModel,label);
        hud_app_version_label(label, sizeof label);
        displayText(kVersionModel,label);
        // read at every refresh: an updated cameras.txt (skill update-speedcam-db) shows without a release
        snprintf(label,sizeof label,"%s: %d cameras",hud_country_name(set_.country),hud_country_count(set_.country));
        displayText(kCamerasInfoModel,label);
        displayText(60u,hud_country_name(set_.country));
        displayText(61u,"Tach1");
        snprintf(label,sizeof label,"Rev range: %d RPM",set_.rev_max);displayText(62u,label);
        displayToggle(63u,set_.shift_light!=0);
    }
    void showStatus() {
        char s[128];
        hud_app_status(&set_, worker_ > 0 && !stopping_, conflict_, restarts_, s, sizeof s);
        if (strcmp(s, status_)) {
            strcpy(status_, s);
            displayText(kStatusModel,s);
        }
    }
    void apply() {
        hud_app_save(&set_, HUD_APP_DIR);
        huddeck_sync(&set_);
        huddeck_camera_update(&set_,&geo_,geoAt_ && bd_mono_ms()-geoAt_<kGeoFreshMs);
        if (!hud_app_wants_worker(&set_)) stopWorker();
        else {
            restarts_ = 0;
            retry_at_ = 0;
            startWorker();
        }
        showModels();
        showStatus();
    }
    template <hud_app_item Item> bool toggle(const bmw::Parcel&) {
        hud_app_toggle(&set_, Item);
        apply();
        return true;
    }
    template <int Choice> bool blink(const bmw::Parcel&) {
        hud_app_set_blink(&set_, Choice);
        apply();
        return true;
    }
    template <int Choice> bool camDist(const bmw::Parcel&) {
        hud_app_set_cam_dist(&set_, Choice);
        apply();
        return true;
    }

    template <int Choice> bool profile(const bmw::Parcel&) {
        set_.profile=Choice;apply();return true;
    }
    template <int Code> bool country(const bmw::Parcel&) {
        set_.country=Code;
        huddeck_load_country(Code);
        stopWorker();
        apply();return true;
    }
    template <int Value> bool revMax(const bmw::Parcel&) {
        set_.rev_max=Value;set_.shift_rpm=Value;apply();return true;
    }
    bool shiftLight(const bmw::Parcel&){set_.shift_light=!set_.shift_light;apply();return true;}

public:
    HUDDeck(bmw::IDispatcher& d, bmw::BasicString<char> name, unsigned maj, unsigned mn,
                bmw::RHMIInterfaceVersion rhmi, const bmw::Bundle& cfg, const bmw::Bundle& res)
        : bmw::PluginApp(d, name, maj, mn, rhmi, cfg, res), worker_(-1), stopping_(false), generation_(0),
          restarts_(0), retry_at_(0), conflict_(0), ncds_(0), cdsSock_(-1), geoSentAt_(0), geoAt_(0), cdsArmed_(false), cdsOn_(false),
          cdsGuard_(false), cdsStartAt_(0), cdsGuardUntil_(0), cdsLines_(0) {
        hud_app_defaults(&set_);
        memset(&geo_,0,sizeof geo_);geo_.heading=-1;
        status_[0] = 0;
        gateway_[0] = 0;
    }
    virtual ~HUDDeck() {
        cdsStop();
        stopWorker();
    }
    virtual bool onFinalize() {
        companion_.close();
        ++generation_;
        cdsStop();
        stopWorker();
        return true;
    }
    // The framework's own CDS callback (vtable slot 30): logged in case values arrive here and not at the delegates.
    virtual bool invokeCDSUpdate(bmw::BasicString<char>& name, bmw::BasicString<unsigned short>& value) {
        if (cdsOn_) {
            const char* n = name.data();
            cdsLog("update", n ? n : "?", value);
        }
        return bmw::PluginApp::invokeCDSUpdate(name, value);
    }
    virtual bool onInit() {
        companion_.bind(*this);
        typedef bmw::Delegate<bool, const bmw::Parcel&> Action;
        Action action;
        action.m_obj = this;
        action.m_exec = &Action::execImpl<HUDDeck, &HUDDeck::toggle<HUD_APP_SPORT_BAR> >;
        addHandler(kSportBarAction, action);
        action.m_exec = &Action::execImpl<HUDDeck, &HUDDeck::toggle<HUD_APP_ALWAYS> >;
        addHandler(kAlwaysAction, action);
        action.m_exec = &Action::execImpl<HUDDeck, &HUDDeck::toggle<HUD_APP_CAMERAS> >;
        addHandler(kCamerasAction, action);
        action.m_exec = &Action::execImpl<HUDDeck, &HUDDeck::toggle<HUD_APP_CAM_ORANGE> >;
        addHandler(kCamOrangeAction, action);
        action.m_exec = &Action::execImpl<HUDDeck, &HUDDeck::blink<0> >; addHandler(kBlinkAction + 0u, action);
        action.m_exec = &Action::execImpl<HUDDeck, &HUDDeck::blink<1> >; addHandler(kBlinkAction + 1u, action);
        action.m_exec = &Action::execImpl<HUDDeck, &HUDDeck::blink<2> >; addHandler(kBlinkAction + 2u, action);
        action.m_exec = &Action::execImpl<HUDDeck, &HUDDeck::blink<3> >; addHandler(kBlinkAction + 3u, action);
        action.m_exec = &Action::execImpl<HUDDeck, &HUDDeck::blink<4> >; addHandler(kBlinkAction + 4u, action);
        action.m_exec = &Action::execImpl<HUDDeck, &HUDDeck::blink<5> >; addHandler(kBlinkAction + 5u, action);
        action.m_exec = &Action::execImpl<HUDDeck, &HUDDeck::blink<6> >; addHandler(kBlinkAction + 6u, action);
        action.m_exec = &Action::execImpl<HUDDeck, &HUDDeck::blink<7> >; addHandler(kBlinkAction + 7u, action);
        action.m_exec = &Action::execImpl<HUDDeck, &HUDDeck::blink<8> >; addHandler(kBlinkAction + 8u, action);
        action.m_exec = &Action::execImpl<HUDDeck, &HUDDeck::blink<9> >; addHandler(kBlinkAction + 9u, action);
        action.m_exec = &Action::execImpl<HUDDeck, &HUDDeck::blink<10> >; addHandler(kBlinkAction + 10u, action);
        action.m_exec = &Action::execImpl<HUDDeck, &HUDDeck::blink<11> >; addHandler(kBlinkAction + 11u, action);
        action.m_exec = &Action::execImpl<HUDDeck, &HUDDeck::blink<12> >; addHandler(kBlinkAction + 12u, action);
        action.m_exec = &Action::execImpl<HUDDeck, &HUDDeck::blink<13> >; addHandler(kBlinkAction + 13u, action);
        action.m_exec = &Action::execImpl<HUDDeck, &HUDDeck::blink<14> >; addHandler(kBlinkAction + 14u, action);
        action.m_exec = &Action::execImpl<HUDDeck, &HUDDeck::blink<15> >; addHandler(kBlinkAction + 15u, action);
        action.m_exec = &Action::execImpl<HUDDeck, &HUDDeck::blink<16> >; addHandler(kBlinkAction + 16u, action);
        action.m_exec = &Action::execImpl<HUDDeck, &HUDDeck::blink<17> >; addHandler(kBlinkAction + 17u, action);
        action.m_exec = &Action::execImpl<HUDDeck, &HUDDeck::blink<18> >; addHandler(kBlinkAction + 18u, action);
        action.m_exec = &Action::execImpl<HUDDeck, &HUDDeck::blink<19> >; addHandler(kBlinkAction + 19u, action);
        action.m_exec = &Action::execImpl<HUDDeck, &HUDDeck::blink<20> >; addHandler(kBlinkAction + 20u, action);
        action.m_exec = &Action::execImpl<HUDDeck, &HUDDeck::blink<21> >; addHandler(kBlinkAction + 21u, action);
        action.m_exec = &Action::execImpl<HUDDeck, &HUDDeck::blink<22> >; addHandler(kBlinkAction + 22u, action);
        action.m_exec = &Action::execImpl<HUDDeck, &HUDDeck::profile<1> >; addHandler(201u,action);
        action.m_exec = &Action::execImpl<HUDDeck, &HUDDeck::revMax<4000> >; addHandler(330u,action);
        action.m_exec = &Action::execImpl<HUDDeck, &HUDDeck::revMax<5000> >; addHandler(331u,action);
        action.m_exec = &Action::execImpl<HUDDeck, &HUDDeck::revMax<6000> >; addHandler(332u,action);
        action.m_exec = &Action::execImpl<HUDDeck, &HUDDeck::revMax<7000> >; addHandler(333u,action);
        action.m_exec = &Action::execImpl<HUDDeck, &HUDDeck::revMax<8000> >; addHandler(334u,action);
        action.m_exec = &Action::execImpl<HUDDeck, &HUDDeck::shiftLight>; addHandler(340u,action);
#define CAM_COUNTRY(code,iso,name,count) action.m_exec = &Action::execImpl<HUDDeck, &HUDDeck::country<code> >; addHandler(10000u+code,action);
#include "hud/countries.inc"
#undef CAM_COUNTRY
        action.m_exec = &Action::execImpl<HUDDeck, &HUDDeck::camDist<0> >;
        addHandler(kCamDistAction + 0u, action);
        action.m_exec = &Action::execImpl<HUDDeck, &HUDDeck::camDist<1> >;
        addHandler(kCamDistAction + 1u, action);
        action.m_exec = &Action::execImpl<HUDDeck, &HUDDeck::camDist<2> >;
        addHandler(kCamDistAction + 2u, action);
        close(open(kLog, O_WRONLY | O_CREAT | O_TRUNC, 0644));   // a fresh log per HMI start
        const DiagnosticGateway gateway(HUD_APP_DIR "/gateway-ip.txt");
        strcpy(gateway_, gateway.host());
        hud_app_load(&set_, HUD_APP_DIR);
        set_.profile=1;
        // a fresh install has no settings.txt, and the worker's own defaults differ (always 0): write the menu's
        hud_app_save(&set_, HUD_APP_DIR);
        huddeck_sync(&set_);
        huddeck_load_country(set_.country);
        huddeck_car_reset();
        unlink("/dev/shmem/huddeck-camera");
        conflict_ = 0;
        cdsArm();
        startWorker();
        showModels();
        showStatus();
        ++generation_;
        postPoll();
        return true;
    }
    virtual bool invokeDataUpdate(unsigned key, const bmw::Parcel& data) {
        if (companion_.poll(key)) return true;
        if (key != kPollKey) return bmw::PluginApp::invokeDataUpdate(key, data);
        unsigned generation;
        if (!data.readUInt32(generation)) return false;
        if (generation != generation_) return true;
        reap();
        startWorker();
        showStatus();
        cdsPoll();
        huddeck_camera_update(&set_,&geo_,geoAt_ && bd_mono_ms()-geoAt_<kGeoFreshMs);
        postPoll();
        return true;
    }

private:
    // ---- CDS probe ----
    void cdsArm() {
        char buf[2048];
        FILE* f = fopen(kCdsConfig, "r");
        if (!f) return;
        size_t n = fread(buf, 1, sizeof buf, f);
        fclose(f);
        ncds_ = hud_cds_parse(buf, n, cds_, HUD_CDS_MAX);
        FILE* log = fopen(kCdsLog, "w");
        if (ncds_ > 0) {
            cdsArmed_ = true;
            cdsStartAt_ = bd_mono_ms() + kCdsStartMs;   // after the HMI is up, from the poll
            if (log) fprintf(log, "CDS armed: %d properties, registering in %u ms\n", ncds_, kCdsStartMs);
        }
        if (log) fclose(log);
    }
    void cdsPoll() {
        uint64_t now = bd_mono_ms();
        if (cdsArmed_ && !cdsOn_ && now >= cdsStartAt_) cdsStart();
        // CDS sends a value only when it changes (car run 6: the gear went quiet for 108 s, the revs for 32 s), and the
        // worker drops data older than 2 s, so each routed value is repeated: unchanged is still the car's value.
        for (int i = 0; cdsOn_ && i < ncds_; ++i)
            if (cds_[i].kind != HUD_CDS_LOG && cdsLast_[i] >= 0 && now - cdsSentAt_[i] >= 500u) cdsSend(i, cdsLast_[i], now);
        // GPS comes at 1 Hz (car run 9): repeat it only while it is fresh, so the worker's stale check can end an alert
        // when the GPS goes quiet (a tunnel) instead of keeping the last camera distance on the HUD
        if (cdsOn_ && geo_.have_pos && now - geoAt_ < kGeoFreshMs && now - geoSentAt_ >= 500u) geoSend(now);
        if (cdsGuard_ && now >= cdsGuardUntil_) {
            remove(kCdsGuard);
            cdsGuard_ = false;
            cdsLogLine("guard removed: the CDS calls came through");
        }
    }
    void cdsStart() {
        int g = open(kCdsGuard, O_WRONLY | O_CREAT | O_TRUNC, 0644);
        if (g >= 0) close(g);
        cdsGuard_ = true;
        cdsGuardUntil_ = bd_mono_ms() + kCdsGuardMs;
        cdsArmed_ = false;
        cdsOn_ = true;
        for (int i = 0; i < HUD_CDS_MAX; ++i) { cdsLast_[i] = -1; cdsSentAt_[i] = 0; }
        memset(&geo_, 0, sizeof geo_);
        geo_.heading = -1;
        cdsSock_ = socket(AF_INET, SOCK_DGRAM, 0);
        if (cdsSock_ >= 0) fcntl(cdsSock_, F_SETFL, fcntl(cdsSock_, F_GETFL) | O_NONBLOCK);
        typedef bmw::Delegate<bool, const bmw::BasicString<unsigned short>&> Watch;
        for (int i = 0; i < ncds_; ++i) {
            char line[160];
            slot_[i].app = this;
            slot_[i].index = i;
            Watch w;
            w.m_obj = &slot_[i];
            w.m_exec = &Watch::execImpl<CdsSlot, &CdsSlot::onValue>;
            bmw::BasicString<char> name(cds_[i].name);
            bool available = cdsIsPropertyAvailable(name);
            snprintf(line, sizeof line, "watch %s kind %d interval %u: available %d", cds_[i].name, (int)cds_[i].kind,
                     cds_[i].interval, available ? 1 : 0);
            cdsLogLine(line);
            cdsAddPropertyChangedEventHandler(name, cds_[i].interval, w);
            cdsGetPropertyAsync(name, w);
        }
    }
    void cdsStop() {
        if (!cdsOn_) return;
        for (int i = 0; i < ncds_; ++i) {
            bmw::BasicString<char> name(cds_[i].name);
            cdsRemovePropertyChangedEventHandler(name);
        }
        cdsOn_ = false;
        if (cdsGuard_) {   // a clean stop is not the crash the guard is for: the next start may register again
            remove(kCdsGuard);
            cdsGuard_ = false;
        }
        if (cdsSock_ >= 0) close(cdsSock_);
        cdsSock_ = -1;
    }
    void cdsLogLine(const char* text) {
        if (cdsLines_ >= kCdsMaxLines) return;
        FILE* log = fopen(kCdsLog, "a");
        if (!log) return;
        fprintf(log, "%llu %s\n", (unsigned long long)bd_mono_ms(), text);
        fclose(log);
        ++cdsLines_;
    }
    void cdsLog(const char* how, const char* name, const bmw::BasicString<unsigned short>& value) {
        char text[HUD_CDS_TEXT], line[HUD_CDS_TEXT + 96];
        long number;
        hud_cds_value(value.data(), HUD_CDS_TEXT, text, sizeof text, &number);
        snprintf(line, sizeof line, "%s %s = %s (%ld)", how, name, text, number);
        cdsLogLine(line);
    }
    bool cdsValue(int i, const bmw::BasicString<unsigned short>& value) {
        if (i < 0 || i >= ncds_ || !cdsOn_) return true;
        char text[HUD_CDS_TEXT];
        long number;
        hud_cds_value(value.data(), HUD_CDS_TEXT, text, sizeof text, &number);
        cdsLog("value", cds_[i].name, value);
        huddeck_car_update(cds_[i].name,text,number);
        if (cds_[i].kind == HUD_CDS_GPS || cds_[i].kind == HUD_CDS_HEADING) {
            if (hud_cds_geo_take(&geo_, cds_[i].kind, text)) {
                if(cds_[i].kind==HUD_CDS_GPS)geoAt_=bd_mono_ms();
                if(geoAt_ && bd_mono_ms()-geoAt_<kGeoFreshMs){geoSend(bd_mono_ms());huddeck_camera_update(&set_,&geo_,1);}
            }
            return true;
        }
        if (cds_[i].kind != HUD_CDS_LOG) cdsLast_[i] = number;
        cdsSend(i, number, bd_mono_ms());
        return true;
    }
    void geoSend(uint64_t now) {
        struct geo_frame f;
        geoSentAt_ = now;
        if (cdsSock_ >= 0 && hud_cds_geo_frame(&geo_, now, &f)) {
            struct sockaddr_in to;
            memset(&to, 0, sizeof to);
            to.sin_family = AF_INET;
            to.sin_port = htons(HUD_APP_UDP_PORT);
            to.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
            sendto(cdsSock_, &f, sizeof f, 0, reinterpret_cast<struct sockaddr*>(&to), sizeof to);   // never blocks
        }
    }
    void cdsSend(int i, long number, uint64_t now) {
        struct drive_frame f;
        cdsSentAt_[i] = now;
        if (cdsSock_ >= 0 && hud_cds_frame(cds_[i].kind, number, now, &f)) {
            struct sockaddr_in to;
            memset(&to, 0, sizeof to);
            to.sin_family = AF_INET;
            to.sin_port = htons(HUD_APP_UDP_PORT);
            to.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
            sendto(cdsSock_, &f, sizeof f, 0, reinterpret_cast<struct sockaddr*>(&to), sizeof to);   // never blocks
        }
    }
};

bool CdsSlot::onValue(const bmw::BasicString<unsigned short>& value) { return app->cdsValue(index, value); }

extern "C" {
PluginAppInfo pluginAppInfo = {1, "HUDDeck", "iDriveDeck", 1, create_app<HUDDeck>, destroy_app};
}
