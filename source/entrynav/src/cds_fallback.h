#ifndef ID6_CDS_FALLBACK_H
#define ID6_CDS_FALLBACK_H

#include "bmw_list.h"
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

// CDS values are delivered as UTF-16 JSON on the HMI dispatcher. They are
// published on change, so an unchanged value remains current until invalidated
// or the subscription ends. Never invent pressure, boost or gearbox readings.
class CdsFallback {
public:
    enum Signal { RPM, SPEED, COOLANT, OIL, HYBRID_SOC, TORQUE, LAT_ACCEL, LON_ACCEL, COUNT };
    enum Property { ENGINE_RPM, ROAD_SPEED, TEMPERATURE, BATTERY_SOC, ENGINE_TORQUE, ACCELERATION, PROPERTY_COUNT };
private:
    bmw::PluginApp* app_;
    unsigned properties_;
    uint64_t subscribe_at_;
    bool subscribed_;
    bool valid_[COUNT];
    double values_[COUNT];
    uint64_t stamps_[COUNT];

    static const char* name(unsigned property) {
        static const char* const names[]={"engine.RPMSpeed", "driving.speedActual",
            "engine.temperature", "sensors.SOCBatteryHybrid", "engine.torque", "driving.acceleration"};
        return names[property];
    }
    static bool number(const char* json, const char* key, double& result) {
        const char* field=strstr(json,key);
        if (!field) return false;
        field+=strlen(key);
        while (*field==' ' || *field=='\t') ++field;
        if (*field++!=':') return false;
        while (*field==' ' || *field=='\t') ++field;
        const bool negative=*field=='-';
        if (negative) ++field;
        if (*field<'0' || *field>'9') return false;
        double value=0;
        while (*field>='0' && *field<='9') {
            value=value*10+(*field++-'0');
            if (value>1000000) return false;
        }
        if (*field=='.') {
            ++field;
            if (*field<'0' || *field>'9') return false;
            double place=0.1;
            while (*field>='0' && *field<='9') {
                value+=place*(*field++-'0');
                place*=0.1;
            }
        }
        while (*field==' ' || *field=='\t') ++field;
        if (*field!=',' && *field!='}') return false;
        result=negative ? -value : value;
        return true;
    }
    void set(Signal signal, const char* json, const char* key, double low, double high, uint64_t now) {
        double value=0;
        valid_[signal]=number(json,key,value) && value>=low && value<=high;
        if (valid_[signal]) { values_[signal]=value; stamps_[signal]=now; }
        else stamps_[signal]=0;
    }
    typedef bmw::Delegate<bool,const bmw::BasicString<unsigned short>&> Handler;
    template <unsigned P> bool receive(const bmw::BasicString<unsigned short>& value) {
        const unsigned short* input=value.raw();
        char json[256];
        unsigned n=0;
        if (input) while (n+1<sizeof json && input[n]) {
            json[n]=input[n]<128 ? static_cast<char>(input[n]) : '?';
            ++n;
        }
        json[n]=0;
        struct timespec time;
        if (clock_gettime(CLOCK_MONOTONIC,&time)!=0) return true;
        apply(P,json,static_cast<uint64_t>(time.tv_sec)*1000+time.tv_nsec/1000000);
        return true;
    }
public:
    CdsFallback():app_(0),properties_(0),subscribe_at_(0),subscribed_(false) { reset(); }
    void reset() {
        memset(valid_,0,sizeof valid_);
        memset(values_,0,sizeof values_);
        memset(stamps_,0,sizeof stamps_);
    }
    void start(bmw::PluginApp& app, unsigned properties, uint64_t now) {
        stop(); app_=&app; properties_=properties; subscribe_at_=now+1500;
    }
    void stop() {
        if (app_ && subscribed_) {
            for (unsigned p=0;p<PROPERTY_COUNT;++p) if (properties_&(1u<<p)) {
                bmw::BasicString<char> property(name(p));
                app_->cdsRemovePropertyChangedEventHandler(property);
            }
        }
        app_=0; subscribed_=false; properties_=0; reset();
    }
    void poll(uint64_t now) {
        if (!app_ || subscribed_ || now<subscribe_at_) return;
        subscribed_=true;
        typedef bool (*Stub)(void*,const bmw::BasicString<unsigned short>&);
        const Stub callbacks[]={&Handler::execImpl<CdsFallback,&CdsFallback::receive<ENGINE_RPM> >,
            &Handler::execImpl<CdsFallback,&CdsFallback::receive<ROAD_SPEED> >,
            &Handler::execImpl<CdsFallback,&CdsFallback::receive<TEMPERATURE> >,
            &Handler::execImpl<CdsFallback,&CdsFallback::receive<BATTERY_SOC> >,
            &Handler::execImpl<CdsFallback,&CdsFallback::receive<ENGINE_TORQUE> >,
            &Handler::execImpl<CdsFallback,&CdsFallback::receive<ACCELERATION> >};
        for (unsigned p=0;p<PROPERTY_COUNT;++p) if (properties_&(1u<<p)) {
            bmw::BasicString<char> property(name(p));
            Handler handler; handler.m_obj=this; handler.m_exec=callbacks[p];
            app_->cdsAddPropertyChangedEventHandler(property,0,handler);
        }
    }
    void apply(unsigned property,const char* json,uint64_t now) {
        switch (property) {
        case ENGINE_RPM: set(RPM,json,"\"RPMSpeed\"",0,16383,now); break;
        case ROAD_SPEED: set(SPEED,json,"\"speedActual\"",0,400,now); break;
        case TEMPERATURE:
            set(COOLANT,json,"\"engine\"",-48,180,now);
            set(OIL,json,"\"oil\"",-48,180,now);
            if (valid_[OIL] && values_[OIL]==0 && valid_[COOLANT] && values_[COOLANT]>30) valid_[OIL]=false;
            break;
        case BATTERY_SOC: set(HYBRID_SOC,json,"\"SOCBatteryHybrid\"",0,100,now); break;
        case ENGINE_TORQUE: set(TORQUE,json,"\"torque\"",-2000,4000,now); break;
        case ACCELERATION:
            set(LAT_ACCEL,json,"\"lateral\"",-50,50,now);
            set(LON_ACCEL,json,"\"longitudinal\"",-50,50,now);
            break;
        }
    }
    bool get(Signal signal,double& value) const {
        if (!valid_[signal]) return false;
        value=values_[signal]; return true;
    }
    uint64_t stamp(Signal signal) const { return valid_[signal] ? stamps_[signal] : 0; }
};

#endif
