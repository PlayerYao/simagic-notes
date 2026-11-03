// Pure engine tests: mock callback only; no bridge.cpp, HID, files, or device I/O.
#include "calibration.h"
#include <array>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

using GXCal::Config;
using GXCal::Error;
using GXCal::Phase;
using GXCal::Session;
using Packet=std::array<uint8_t,65>;
static unsigned assertions=0,failures=0;
static void expect(bool ok,const std::string& label) {
    ++assertions;
    if(!ok) { ++failures; std::printf("FAIL %s\n",label.c_str()); }
}
static bool equal(const Config& a,const Config& b) {
    return a.comb1==b.comb1&&a.comb2==b.comb2&&a.mode==b.mode&&
        a.hComp==b.hComp&&a.sComp==b.sComp&&a.pull==b.pull;
}
static Config fixture() {
    Config c; c.comb1=true; c.comb2=false; c.mode=0; // Preserve AUTO in every successful snapshot/apply.
    c.hComp=0x1234; c.sComp=0xABCD; c.pull=true; return c;
}
// Independent wire expectations from GX software's recovered Python protocol,
// not production makeControl()/makeApply(). All unwritten bytes must be zero.
static Packet control(uint8_t command) { Packet p={}; p[1]=1; p[2]=command; return p; }
static Packet apply(const Config& c) {
    Packet p={}; p[1]=2; p[2]=c.comb1?1:0; p[3]=c.comb2?1:0; p[4]=c.mode;
    p[5]=uint8_t(c.hComp&255); p[6]=uint8_t(c.hComp/256);
    p[7]=uint8_t(c.sComp&255); p[8]=uint8_t(c.sComp/256); p[9]=c.pull?1:0;
    return p;
}
struct Mock {
    std::vector<Packet> attempts,accepted;
    size_t failAt=0;
    static bool send(void* context,const uint8_t bytes[65]) {
        auto& self=*static_cast<Mock*>(context); Packet p;
        std::memcpy(p.data(),bytes,p.size()); self.attempts.push_back(p);
        if(self.failAt==self.attempts.size()) return false;
        self.accepted.push_back(p); return true;
    }
    GXCal::Sink sink() { return {send,this}; }
};
static std::array<uint8_t,17> raw(uint16_t value) {
    std::array<uint8_t,17> r={};
    for(unsigned i=0;i<6;++i) { unsigned v=value+i*257; r[4+i*2]=uint8_t(v>>8); r[5+i*2]=uint8_t(v); }
    return r;
}
static void motion(Session& s) {
    auto a=raw(0x1234),b=raw(0x1234+200); GXCal::observe(s,a.data()); GXCal::observe(s,b.data());
}
static void completeState(const Session& s,const char* label) {
    expect(s.phase==Phase::Complete&&s.error==Error::None&&s.queryReady&&s.querySuccess,label);
}
static void failedState(const Session& s,Error error,const char* label) {
    expect(s.phase==Phase::Failed&&s.error==error&&s.queryReady&&!s.querySuccess,label);
}
static void flows() {
    for(int mode=0;mode<=1;++mode) {
        const std::string label=mode?"SQ":"H"; Config c=fixture(); Mock m; Session s;
        expect(GXCal::start(s,mode,c,m.sink()),label+" starts");
        expect(s.phase==Phase::Active&&!s.queryReady&&!s.querySuccess,label+" active before completion");
        expect(m.attempts==std::vector<Packet>{control(mode?3:1)},label+" exact 65-byte START");
        expect(GXCal::start(s,mode,c,m.sink())&&m.attempts.size()==1,label+" duplicate active START sends nothing");
        Config other=c; other.hComp++;
        expect(GXCal::start(s,1-mode,other,m.sink())&&m.attempts.size()==1&&equal(s.saved,c)&&s.mode==mode,
            label+" conflicting duplicate START cannot replace snapshot or mode");
        motion(s);
        expect(GXCal::finish(s,true,true,c,m.sink()),label+" finishes");
        expect(m.attempts==std::vector<Packet>{control(mode?3:1),control(mode?4:2),apply(c)},
            label+" exact START STOP APPLY order and snapshot bytes");
        completeState(s,(label+" done=true success=true").c_str());
        expect(equal(s.saved,c),label+" preserves original configuration snapshot");
        expect(GXCal::finish(s,true,true,other,m.sink())&&m.attempts.size()==3,label+" repeated FINISH never resends");
    }
    { Session s; Mock m; Config c=fixture();
      expect(!GXCal::start(s,-1,c,m.sink())&&m.attempts.empty(),"selection cancellation emits zero frames");
      expect(s.phase==Phase::Idle&&s.error==Error::Cancelled&&s.queryReady&&!s.querySuccess,"cancelled selection state"); }
    { Session s; Mock m; Config c=fixture();
      expect(!GXCal::finish(s,true,true,c,m.sink())&&m.attempts.empty(),"FINISH without session emits zero frames");
      expect(s.phase==Phase::Idle&&s.error==Error::NoSession&&s.queryReady&&!s.querySuccess,"no-session completed false query"); }
    { Session s; Mock m; Config c=fixture(); c.mode=3;
      expect(!GXCal::start(s,0,c,m.sink())&&m.attempts.empty(),"invalid source mode rejected before START");
      failedState(s,Error::ConfigInvalid,"invalid source config failure state"); }
}
static void unfinishedAndMotion() {
    Config c=fixture();
    { Session s; Mock m; GXCal::start(s,0,c,m.sink()); motion(s);
      expect(!GXCal::finish(s,false,true,c,m.sink()),"user not finished is not successful");
      expect(s.phase==Phase::Active&&s.error==Error::NotConfirmed&&s.queryReady&&!s.querySuccess&&m.attempts.size()==1,
          "user not finished remains Active, done=true success=false, no STOP/APPLY");
      expect(GXCal::finish(s,true,true,c,m.sink()),"user can later confirm the same active session"); }
    for(unsigned delta: {0u,32u,99u,100u}) {
        Session s; Mock m; GXCal::start(s,1,c,m.sink()); auto a=raw(1000),b=raw(uint16_t(1000+delta));
        GXCal::observe(s,a.data()); GXCal::observe(s,b.data());
        expect(GXCal::hasMotion(s)==(delta>=100),"motion boundary delta="+std::to_string(delta));
        bool result=GXCal::finish(s,true,true,c,m.sink());
        if(delta<100) {
            expect(!result&&s.phase==Phase::Active&&s.error==Error::NoMotion&&s.queryReady&&!s.querySuccess&&m.attempts.size()==1,
                "insufficient motion remains Active with false completed query delta="+std::to_string(delta));
            motion(s); expect(GXCal::finish(s,true,true,c,m.sink()),"insufficient session can later finish after movement");
        } else expect(result&&m.attempts.size()==3,"100-unit auxiliary movement allows user-confirmed finish");
    }
    for(unsigned channel=0;channel<6;++channel) {
        Session s; Mock m; GXCal::start(s,0,c,m.sink()); auto a=raw(1000),b=a;
        unsigned moved=1000+channel*257+100; b[4+channel*2]=uint8_t(moved>>8); b[5+channel*2]=uint8_t(moved);
        GXCal::observe(s,a.data()); GXCal::observe(s,b.data());
        expect(GXCal::hasMotion(s)&&m.attempts.size()==1,"any single analog channel is auxiliary movement, never automatic finish "+std::to_string(channel));
    }
    { Session s; Mock m; GXCal::start(s,0,c,m.sink()); auto r=raw(0x1234);
      GXCal::observe(s,r.data());
      expect(s.samples==1&&s.low[0]==0x1234&&s.high[5]==0x1739&&!GXCal::hasMotion(s),"raw offsets and BE16 decode; one sample insufficient");
      auto buttonsOnly=r; buttonsOnly[1]=0xFF; buttonsOnly[2]=0x07; buttonsOnly[3]=0xAA; buttonsOnly[16]=1;
      GXCal::observe(s,buttonsOnly.data());
      expect(s.samples==2&&!GXCal::hasMotion(s),"buttons, unused byte and lift do not substitute for analog movement");
      r[0]=1; GXCal::observe(s,r.data()); r[0]=0; r[16]=2; GXCal::observe(s,r.data()); GXCal::observe(s,nullptr);
      expect(s.samples==2,"invalid ID/lift/null reports ignored"); }
    { Session s; auto r=raw(1000); GXCal::observe(s,r.data()); expect(s.samples==0,"inactive session ignores reports"); }
}
static void snapshotsAndTransportFailures() {
    Config c=fixture();
    for(unsigned changed=0;changed<6;++changed) {
        Config current=c;
        switch(changed) { case 0:current.comb1=!current.comb1;break;case 1:current.comb2=!current.comb2;break;
            case 2:current.mode=1;break;case 3:++current.hComp;break;case 4:++current.sComp;break;case 5:current.pull=!current.pull;break; }
        Session s; Mock m; GXCal::start(s,0,c,m.sink()); motion(s);
        expect(!GXCal::finish(s,true,true,current,m.sink()),"changed snapshot field rejected "+std::to_string(changed));
        expect(m.attempts==std::vector<Packet>{control(1),control(2)},"config change sends STOP but no APPLY "+std::to_string(changed));
        failedState(s,Error::ConfigChanged,"changed configuration failed state");
        expect(!GXCal::finish(s,true,true,c,m.sink())&&m.attempts.size()==2,"failed changed-config FINISH is idempotent");
    }
    { Session s; Mock m; GXCal::start(s,1,c,m.sink()); motion(s);
      expect(!GXCal::finish(s,true,false,c,m.sink()),"missing/invalid current configuration prevents APPLY");
      expect(m.attempts==std::vector<Packet>{control(3),control(4)},"invalid current config still sends STOP, no APPLY");
      failedState(s,Error::ConfigInvalid,"invalid current configuration failed state"); }
    for(int mode=0;mode<=1;++mode) for(size_t failAt=1;failAt<=3;++failAt) {
        Session s; Mock m; m.failAt=failAt;
        bool started=GXCal::start(s,mode,c,m.sink());
        if(started) { motion(s); expect(!GXCal::finish(s,true,true,c,m.sink()),"mock sink failure cannot finish successfully"); }
        else expect(failAt==1,"only failed START prevents activation");
        failedState(s,Error::Transport,"sink false (timeout/disconnect/write failure) becomes failed state");
        std::vector<Packet> all={control(mode?3:1),control(mode?4:2),apply(c)};
        all.resize(failAt);
        expect(m.attempts==all&&m.accepted.size()==failAt-1,"failure stops at exact frame; no retry or following frame");
        expect(!GXCal::finish(s,true,true,c,m.sink())&&m.attempts.size()==failAt,"repeated failed FINISH sends no retry");
    }
    { Session s; GXCal::Sink empty; expect(!GXCal::start(s,0,c,empty),"null transport refused");
      failedState(s,Error::Transport,"null transport failed state"); }
}
static const char* lines[]={u8"组合开关1 = True\n",u8"组合开关2 = false\n",u8"序列档开关 = 0\n",
    u8"H档补偿 = 4660\n",u8"序列档补偿 = 43981\n",u8"提拉按钮开关 = TRUE\n"};
static std::string text(int omitted=-1) {
    std::string result="[main]\n"; for(int i=0;i<6;++i) if(i!=omitted) result+=lines[i]; return result;
}
static bool parses(const std::string& value,Config& c) { return GXCal::parseConfig(value.data(),value.size(),&c); }
static std::string replace(std::string value,const std::string& from,const std::string& to) {
    auto i=value.find(from); expect(i!=std::string::npos,"test fixture replacement exists");
    if(i!=std::string::npos) value.replace(i,from.size(),to); return value;
}
static void configParsing() {
    Config c=fixture(),out;
    expect(parses(text(),out)&&equal(out,c),"UTF8 Chinese required keys parse exact snapshot");
    expect(parses(std::string("\xEF\xBB\xBF")+text(),out)&&equal(out,c),"UTF8 BOM accepted");
    auto crlf=text(); for(size_t p=0;(p=crlf.find('\n',p))!=std::string::npos;p+=2) crlf.insert(p,1,'\r');
    expect(parses(crlf,out)&&equal(out,c),"CRLF accepted");
    auto caseText=replace(text(),"[main]","[MAIN]"); caseText=replace(caseText,"H", "h");
    expect(parses(caseText,out)&&equal(out,c),"ASCII section/H case insensitive");
    expect(parses(text()+u8"语言 = 1\n; 备注😀\n",out)&&equal(out,c),"unrelated vendor UI fields and valid Unicode untouched");
    for(int i=0;i<6;++i) {
        out=c; expect(!parses(text(i),out)&&equal(out,c),"missing required key rejected without overwriting snapshot "+std::to_string(i));
        expect(!parses(text()+lines[i],out),"duplicate required key rejected "+std::to_string(i));
    }
    expect(!parses(std::string("[main]\n")+text(),out),"duplicate leading main section rejected");
    expect(!parses(text()+"[main]\n",out),"duplicate trailing main section rejected");
    expect(!parses(text()+"[MAIN]\n",out),"duplicate case-folded main section rejected");
    expect(!parses(text()+u8"h档补偿 = 0\n",out),"case-folded duplicate compensation key rejected");
    expect(!parses(text()+"[Other]\na=1\n[other]\nb=2\n",out),"duplicate unrelated section rejected case-insensitively");
    expect(!parses(text()+u8"语言 = 0\n语言 = 1\n",out),"duplicate unrelated vendor key rejected");
    expect(!parses(text()+"[other]\nfield=1\nFIELD=2\n",out),"duplicate key in unrelated section rejected");
    expect(!parses(std::string("bare=1\n")+text(),out),"bare key before first section rejected");
    std::vector<std::pair<std::string,std::string>> invalid={
        {"True","1"},{"false","yes"},{"= 0\n","= 3\n"},{"= 0\n","= -1\n"},
        {"4660","65536"},{"4660","-1"},{"4660","12.5"},{"4660",""},{"43981","429496729600"},
        {"[main]","[other]"},{"[main]","[main"},{"H档补偿 = 4660","H档补偿 4660"}};
    for(const auto& bad:invalid) expect(!parses(replace(text(),bad.first,bad.second),out),"invalid cfg syntax/value rejected");
    expect(!parses(replace(text(),"4660",std::string(6000,'9')),out),"6000-digit compensation rejected without integer overflow");
    expect(!parses(replace(text(),"4660",std::string(6000,'0')+"65536"),out),"extremely long leading-zero out-of-range value rejected");
    for(const auto& bad:std::vector<std::string>{std::string("\x80"),std::string("\xC0\x80"),std::string("\xED\xA0\x80"),
            std::string("\xF4\x90\x80\x80"),std::string("\xF0\x90\x80"),std::string(1,'\0')}) {
        expect(!parses(text()+"#"+bad,out),"invalid UTF8/NUL rejected even in comment");
    }
    auto extremes=replace(replace(text(),"4660","0"),"43981","65535");
    expect(parses(extremes,out)&&out.hComp==0&&out.sComp==65535,"uint16 compensation endpoints accepted");
    expect(parses(text(),out)&&out.mode==0,"successful original configuration stays AUTO0");
    expect(!GXCal::parseConfig(nullptr,1,&out)&&!GXCal::parseConfig("",0,&out)&&
        !GXCal::parseConfig(text().data(),text().size(),nullptr),"null/empty parser inputs rejected");
    expect(!parses(text()+std::string(65537,' '),out),"oversize cfg text rejected");
    expect(GXCal::sameConfig(c,c),"snapshot equality reflexive");
    for(unsigned i=0;i<6;++i) {
        Config changed=c;
        switch(i) { case 0:changed.comb1=false;break;case 1:changed.comb2=true;break;case 2:changed.mode=1;break;
            case 3:changed.hComp++;break;case 4:changed.sComp++;break;case 5:changed.pull=false;break; }
        expect(!GXCal::sameConfig(c,changed),"snapshot equality detects every field "+std::to_string(i));
    }
}
static void whitelist() {
    Config c=fixture(); Packet generated;
    for(uint8_t command=1;command<=4;++command) {
        auto p=control(command); GXCal::makeControl(command,generated.data());
        expect(generated==p&&GXCal::validPacket(p.data(),c),"control whitelist exact command "+std::to_string(command));
        bool mutationRejected=true;
        for(size_t i=0;i<p.size();++i) { auto mutated=p; mutated[i]^=0x80; mutationRejected&=!GXCal::validPacket(mutated.data(),c); }
        expect(mutationRejected,"all 65 control byte mutations rejected");
    }
    auto p=apply(c); GXCal::makeApply(c,generated.data());
    expect(generated==p&&GXCal::validPacket(p.data(),c),"apply whitelist exact original snapshot and LE16 compensation");
    bool mutationRejected=true;
    for(size_t i=0;i<p.size();++i) { auto mutated=p; mutated[i]^=0x80; mutationRejected&=!GXCal::validPacket(mutated.data(),c); }
    expect(mutationRejected,"all 65 apply byte mutations rejected");
    for(uint8_t unknown: {uint8_t(0),uint8_t(5),uint8_t(0xFF)}) { auto bad=control(unknown); expect(!GXCal::validPacket(bad.data(),c),"unknown control command refused"); }
    auto bad=p; bad[1]=0x81; expect(!GXCal::validPacket(bad.data(),c),"unrelated command class refused");
    expect(!GXCal::validPacket(nullptr,c),"null packet refused");
    Config changed=c; changed.hComp++; expect(!GXCal::validPacket(p.data(),changed),"apply cannot use another parameter snapshot");
}
static void queryConcurrency() {
    struct RequestContext { bool rejected=false; } a,b;
    auto query=[](const Session& s,bool inFlight,const RequestContext& request,bool wantDone,bool wantSuccess,const char* label) {
        bool done=!wantDone,success=!wantSuccess;
        GXCal::queryReply(s,inFlight,request.rejected,done,success);
        expect(done==wantDone&&success==wantSuccess,label);
    };
    Session s; // Start is still running; no Active state has been published yet.
    query(s,true,a,false,false,"A accepted Start in flight stays pending");
    b.rejected=true;
    query(s,true,b,true,false,"B rejected Stop finishes false immediately while Start is in flight");
    s.phase=Phase::Active;
    query(s,false,a,false,false,"A published Active session remains pending before Finish");
    query(s,false,b,true,false,"B rejection remains owned by B after Active is published");
    b.rejected=false; // A new explicitly accepted request clears only B's rejection.
    query(s,false,b,false,false,"B accepted next operation clears B rejection and reads Active normally");
    s.queryReady=true; s.querySuccess=true;
    b.rejected=true;
    query(s,true,a,false,false,"A accepted Stop cannot publish stale done/success during actual I/O");
    query(s,true,b,true,false,"B overlapping rejected Stop is done/false without affecting A in flight");
    s.phase=Phase::Complete;
    query(s,false,a,true,true,"A successful Stop publishes done/success only after I/O ends");
    query(s,false,b,true,false,"B rejected request cannot inherit A terminal success");
    expect(!a.rejected&&b.rejected,"same-connection A/B rejection contexts remain independent");
    b.rejected=false;
    query(s,false,b,true,true,"B later accepted request can read terminal result after clearing own rejection");
    s=Session{}; s.phase=Phase::Active;
    query(s,false,b,false,false,"B accepted new active session does not retain prior terminal completion");
    s.queryReady=true; s.error=Error::NoMotion;
    query(s,false,a,true,false,"unfinished active movement attempt has done/false query");
    s.phase=Phase::Failed; s.error=Error::Transport;
    query(s,false,a,true,false,"transport failure reports done/false after I/O ends");
}
int main() {
    flows(); unfinishedAndMotion(); snapshotsAndTransportFailures(); configParsing(); whitelist(); queryConcurrency();
    std::printf("MOCK ONLY: no bridge, HID, real transport, filesystem configuration or device access.\n");
    std::printf("FINAL assertions=%u failures=%u\n",assertions,failures); return failures?1:0;
}
