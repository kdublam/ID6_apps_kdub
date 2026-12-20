#include <assert.h>
#include <map>
#include <string>

// Minimal local dispatcher fixture that invokes the same delegates as the HMI.
#define BMW_LIST_H
namespace bmw {
template <class T> class BasicString {
    const T* data_;
public:
    explicit BasicString(const T* data):data_(data) {}
    const T* raw() const { return data_; }
};
template <class R,class A> struct Delegate {
    void* m_obj;
    R (*m_exec)(void*,A);
    template <class C,R (C::*M)(A)> static R execImpl(void* self,A value) {
        return (static_cast<C*>(self)->*M)(value);
    }
};
class PluginApp {
public:
    typedef Delegate<bool,const BasicString<unsigned short>&> Handler;
    std::map<std::string,Handler> handlers;
    void cdsAddPropertyChangedEventHandler(BasicString<char>& property,unsigned,const Handler& handler) {
        handlers[property.raw()]=handler;
    }
    void cdsRemovePropertyChangedEventHandler(BasicString<char>& property) { handlers.erase(property.raw()); }
    void publish(const char* property,const char* data) {
        unsigned short wide[256]; unsigned i=0;
        do { wide[i]=static_cast<unsigned char>(data[i]); } while (data[i++] && i<256);
        assert(i<256);
        assert(handlers.count(property));
        const Handler& handler=handlers[property];
        assert(handler.m_exec(handler.m_obj,BasicString<unsigned short>(wide)));
    }
};
}
#include "cds_fallback.h"
#include <math.h>

int main() {
    CdsFallback cds;
    double value=0;
    assert(!cds.get(CdsFallback::RPM,value));
    cds.apply(CdsFallback::ENGINE_RPM,"{\"RPMSpeed\":1800}",1000);
    assert(cds.get(CdsFallback::RPM,value) && value==1800);
    assert(cds.stamp(CdsFallback::RPM)==1000);
    cds.apply(CdsFallback::ROAD_SPEED,"{\"speedActual\":0}",1100);
    assert(cds.get(CdsFallback::SPEED,value) && value==0);
    cds.apply(CdsFallback::TEMPERATURE,"{\"temperature\":{\"engine\":90,\"oil\":84}}",1200);
    assert(cds.get(CdsFallback::COOLANT,value) && value==90);
    assert(cds.get(CdsFallback::OIL,value) && value==84);
    cds.apply(CdsFallback::BATTERY_SOC,"{\"SOCBatteryHybrid\":62.75}",1300);
    assert(cds.get(CdsFallback::HYBRID_SOC,value) && fabs(value-62.75)<0.001);
    cds.apply(CdsFallback::TEMPERATURE,"{\"temperature\":{\"engine\":90,\"oil\":0}}",1400);
    assert(!cds.get(CdsFallback::OIL,value));
    assert(cds.get(CdsFallback::COOLANT,value) && value==90);
    cds.apply(CdsFallback::ENGINE_RPM,"{\"RPMSpeed\":65535}",1500);
    assert(!cds.get(CdsFallback::RPM,value));
    cds.apply(CdsFallback::ROAD_SPEED,"{\"error\":401}",1600);
    assert(!cds.get(CdsFallback::SPEED,value));
    cds.apply(CdsFallback::BATTERY_SOC,"{\"SOCBatteryHybrid\":255.00}",1700);
    assert(!cds.get(CdsFallback::HYBRID_SOC,value));
    cds.apply(CdsFallback::ENGINE_TORQUE,"{\"torque\":380}",1800);
    assert(cds.get(CdsFallback::TORQUE,value) && value==380);
    cds.apply(CdsFallback::ACCELERATION,"{\"acceleration\":{\"lateral\":-0.19,\"longitudinal\":65535.00}}",1900);
    assert(cds.get(CdsFallback::LAT_ACCEL,value) && fabs(value+0.19)<0.001);
    assert(!cds.get(CdsFallback::LON_ACCEL,value));
    cds.apply(CdsFallback::ACCELERATION,"{\"acceleration\":{\"lateral\":0,\"longitudinal\":0}}",2000);
    assert(cds.get(CdsFallback::LAT_ACCEL,value) && value==0);
    assert(cds.get(CdsFallback::LON_ACCEL,value) && value==0);
    cds.reset();
    assert(!cds.get(CdsFallback::COOLANT,value));
    bmw::PluginApp app;
    cds.start(app,(1u<<CdsFallback::ENGINE_RPM)|(1u<<CdsFallback::TEMPERATURE)|(1u<<CdsFallback::ENGINE_TORQUE)|(1u<<CdsFallback::ACCELERATION),1000);
    cds.poll(2499);
    assert(app.handlers.empty());
    cds.poll(2500);
    assert(app.handlers.size()==4);
    app.publish("engine.RPMSpeed","{\"RPMSpeed\":2350}");
    assert(cds.get(CdsFallback::RPM,value) && value==2350);
    app.publish("engine.temperature","{\"temperature\":{\"engine\":85,\"oil\":75}}");
    assert(cds.get(CdsFallback::OIL,value) && value==75);
    app.publish("driving.acceleration","{\"acceleration\":{\"lateral\":0.5,\"longitudinal\":-0.25}}");
    assert(cds.get(CdsFallback::LON_ACCEL,value) && value==-0.25);
    app.publish("engine.torque","{\"torque\":123}");
    assert(cds.get(CdsFallback::TORQUE,value) && value==123);
    cds.stop();
    assert(app.handlers.empty() && !cds.get(CdsFallback::RPM,value));
    return 0;
}
