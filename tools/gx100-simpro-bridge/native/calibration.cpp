#include "calibration.h"
#include <string.h>
namespace GXCal {
static bool utf8Valid(const unsigned char* p,size_t n) {
    for (size_t i=0;i<n;) {
        unsigned c=p[i++], value=0, count=0, minimum=0;
        if (c<0x80) { if (!c) return false; continue; }
        if (c>=0xc2 && c<=0xdf) { value=c&31; count=1; minimum=0x80; }
        else if (c>=0xe0 && c<=0xef) { value=c&15; count=2; minimum=0x800; }
        else if (c>=0xf0 && c<=0xf4) { value=c&7; count=3; minimum=0x10000; }
        else return false;
        if (n-i<count) return false;
        while (count--) { unsigned d=p[i++]; if ((d&0xc0)!=0x80) return false; value=(value<<6)|(d&63); }
        if (value<minimum || value>0x10ffff || (value>=0xd800 && value<=0xdfff)) return false;
    }
    return true;
}
static char lower(char c) { return c>='A' && c<='Z'?c+32:c; }
static bool equal(const char* p,size_t n,const char* expected) {
    if (strlen(expected)!=n) return false;
    for (size_t i=0;i<n;i++) if (lower(p[i])!=lower(expected[i])) return false;
    return true;
}
static bool whitespace(char c) { return c==' ' || c=='\t' || c=='\r'; }
static void trim(const char*& p,size_t& n) {
    while (n && whitespace(*p)) { ++p; --n; }
    while (n && whitespace(p[n-1])) --n;
}
static bool number(const char* p,size_t n,unsigned limit,unsigned& result) {
    if (!n) return false;
    unsigned v=0;
    for (size_t i=0;i<n;i++) { if (p[i]<'0' || p[i]>'9') return false; v=v*10+(p[i]-'0'); if (v>limit) return false; }
    result=v; return true;
}
bool parseConfig(const char* utf8,size_t length,Config* output) {
    if (!utf8 || !output || !length || length>65536 || !utf8Valid((const unsigned char*)utf8,length)) return false;
    if (length>=3 && (unsigned char)utf8[0]==0xef && (unsigned char)utf8[1]==0xbb && (unsigned char)utf8[2]==0xbf) { utf8+=3; length-=3; }
    Config result; unsigned seen=0; bool main=false;
    struct Name { const char* text; size_t length; unsigned section; };
    Name sections[32]={}, keysSeen[128]={}; unsigned sectionCount=0,keyCount=0,currentSection=0;
    for (size_t offset=0;offset<length;) {
        size_t end=offset; while (end<length && utf8[end]!='\n') ++end;
        const char* line=utf8+offset; size_t count=end-offset; offset=end+1; trim(line,count);
        if (!count || line[0]=='#' || line[0]==';') continue;
        if (line[0]=='[') {
            if (count<3 || line[count-1]!=']' || sectionCount==32) return false;
            const char* section=line+1; size_t sectionLength=count-2;
            for (unsigned i=0;i<sectionCount;i++) {
                bool same=sections[i].length==sectionLength;
                for (size_t j=0;same && j<sectionLength;j++) same=lower(sections[i].text[j])==lower(section[j]);
                if (same) return false;
            }
            currentSection=sectionCount; sections[sectionCount++]={section,sectionLength,currentSection};
            main=equal(section,sectionLength,"main"); continue;
        }
        if (!sectionCount) return false;
        size_t split=0; while (split<count && line[split]!='=') ++split;
        if (split==count) return false;
        const char* key=line; size_t keyLength=split; trim(key,keyLength);
        const char* value=line+split+1; size_t valueLength=count-split-1; trim(value,valueLength);
        if (!keyLength || keyCount==128) return false;
        for (unsigned i=0;i<keyCount;i++) {
            bool same=keysSeen[i].section==currentSection && keysSeen[i].length==keyLength;
            for (size_t j=0;same && j<keyLength;j++) same=lower(keysSeen[i].text[j])==lower(key[j]);
            if (same) return false;
        }
        keysSeen[keyCount++]={key,keyLength,currentSection};
        if (!main) continue;
        int item=-1;
        const char* keys[]={"组合开关1","组合开关2","序列档开关","h档补偿","序列档补偿","提拉按钮开关"};
        for (int i=0;i<6;i++) if (equal(key,keyLength,keys[i])) item=i;
        if (item<0) continue; // Language and unrelated vendor UI settings are untouched.
        if (seen&(1u<<item)) return false;
        seen|=1u<<item;
        if (item==0 || item==1 || item==5) {
            bool flag;
            if (equal(value,valueLength,"true")) flag=true;
            else if (equal(value,valueLength,"false")) flag=false;
            else return false;
            if (item==0) result.comb1=flag; else if (item==1) result.comb2=flag; else result.pull=flag;
        } else {
            unsigned v;
            if (!number(value,valueLength,item==2?2:65535,v)) return false;
            if (item==2) result.mode=(uint8_t)v; else if (item==3) result.hComp=(uint16_t)v; else result.sComp=(uint16_t)v;
        }
    }
    if (seen!=63) return false;
    *output=result; return true;
}
bool sameConfig(const Config& a,const Config& b) {
    return a.comb1==b.comb1 && a.comb2==b.comb2 && a.mode==b.mode && a.hComp==b.hComp && a.sComp==b.sComp && a.pull==b.pull;
}
void makeControl(uint8_t command,uint8_t output[65]) { memset(output,0,65); output[1]=1; output[2]=command; }
void makeApply(const Config& c,uint8_t output[65]) {
    memset(output,0,65); output[1]=2; output[2]=c.comb1; output[3]=c.comb2; output[4]=c.mode;
    output[5]=(uint8_t)c.hComp; output[6]=(uint8_t)(c.hComp>>8);
    output[7]=(uint8_t)c.sComp; output[8]=(uint8_t)(c.sComp>>8); output[9]=c.pull;
}
bool validPacket(const uint8_t packet[65],const Config& snapshot) {
    if (!packet || packet[0]) return false;
    uint8_t expected[65];
    if (packet[1]==1 && packet[2]>=1 && packet[2]<=4) makeControl(packet[2],expected);
    else if (packet[1]==2 && snapshot.mode<=2) makeApply(snapshot,expected);
    else return false;
    return memcmp(packet,expected,65)==0;
}
static bool send(Session& s,Sink sink,const uint8_t packet[65]) {
    if (!validPacket(packet,s.saved) || !sink.send || !sink.send(sink.context,packet)) {
        s.phase=Phase::Failed; s.error=Error::Transport; s.queryReady=true; s.querySuccess=false; return false;
    }
    return true;
}
bool start(Session& s,int mode,const Config& config,Sink sink) {
    if (s.phase==Phase::Active) return true;
    s=Session{}; s.saved=config; s.mode=mode;
    if (mode!=0 && mode!=1) { s.error=Error::Cancelled; s.queryReady=true; return false; }
    if (config.mode>2) { s.error=Error::ConfigInvalid; s.phase=Phase::Failed; s.queryReady=true; return false; }
    uint8_t packet[65]; makeControl(mode?3:1,packet);
    if (!send(s,sink,packet)) return false;
    s.phase=Phase::Active; return true;
}
void observe(Session& s,const uint8_t report[17]) {
    if (s.phase!=Phase::Active || !report || report[0]!=0 || report[16]>1) return;
    for (unsigned i=0;i<6;i++) {
        uint16_t v=(uint16_t)((report[4+i*2]<<8)|report[5+i*2]);
        if (!s.seeded || v<s.low[i]) s.low[i]=v;
        if (!s.seeded || v>s.high[i]) s.high[i]=v;
    }
    s.seeded=true; if (s.samples!=UINT32_MAX) ++s.samples;
}
bool hasMotion(const Session& s) {
    if (s.samples<2) return false;
    // Auxiliary motion evidence only. No unproven channel-to-gear correspondence.
    for (unsigned i=0;i<6;i++) if (s.high[i]-s.low[i]>=100) return true;
    return false;
}
bool finish(Session& s,bool confirmed,bool configValid,const Config& current,Sink sink) {
    if (s.phase==Phase::Complete || s.phase==Phase::Failed) return s.querySuccess;
    s.queryReady=true; s.querySuccess=false;
    if (s.phase!=Phase::Active) { s.error=Error::NoSession; return false; }
    if (!confirmed) { s.error=Error::NotConfirmed; return false; }
    if (!hasMotion(s)) { s.error=Error::NoMotion; return false; }
    uint8_t packet[65]; makeControl(s.mode?4:2,packet);
    if (!send(s,sink,packet)) return false;
    if (!configValid || !sameConfig(s.saved,current)) {
        s.error=configValid?Error::ConfigChanged:Error::ConfigInvalid; s.phase=Phase::Failed; return false;
    }
    makeApply(s.saved,packet);
    if (!send(s,sink,packet)) return false;
    s.phase=Phase::Complete; s.error=Error::None; s.querySuccess=true; return true;
}
void queryReply(const Session& s,bool inFlight,bool rejected,bool& done,bool& success) {
    done=rejected || (!inFlight && s.queryReady);
    success=done && !rejected && s.querySuccess;
}
const char* errorName(Error e) {
    switch(e) {
    case Error::None:return "none"; case Error::Cancelled:return "selection-cancelled";
    case Error::ConfigInvalid:return "configuration-invalid"; case Error::ConfigChanged:return "configuration-changed";
    case Error::NoSession:return "no-active-session"; case Error::NoMotion:return "raw-motion-not-observed";
    case Error::NotConfirmed:return "user-not-finished"; case Error::Transport:return "transport-failed";
    }
    return "unknown";
}
}
