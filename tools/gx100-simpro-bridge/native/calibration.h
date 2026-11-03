#pragma once
#include <stddef.h>
#include <stdint.h>
namespace GXCal {
struct Config {
    bool comb1=false, comb2=false; uint8_t mode=0;
    uint16_t hComp=0, sComp=0; bool pull=false;
};
enum class Phase { Idle, Active, Complete, Failed };
enum class Error { None, Cancelled, ConfigInvalid, ConfigChanged, NoSession, NoMotion, NotConfirmed, Transport };
struct Session {
    Phase phase=Phase::Idle; Error error=Error::None; Config saved={}; int mode=0;
    bool queryReady=false, querySuccess=false, seeded=false;
    uint16_t low[6]={}, high[6]={}; uint32_t samples=0;
};
using Send65 = bool (*)(void* context,const uint8_t packet[65]);
struct Sink { Send65 send=nullptr; void* context=nullptr; };
// Strict UTF-8 cfg text, [main], six required keys; no files or hardware touched.
bool parseConfig(const char* utf8,size_t length,Config* output);
bool sameConfig(const Config& a,const Config& b);
void makeControl(uint8_t command,uint8_t output[65]);
void makeApply(const Config& config,uint8_t output[65]);
bool validPacket(const uint8_t packet[65],const Config& snapshot);
// mode 0=H, 1=SQ, -1=selection cancelled. An Active duplicate never sends again.
bool start(Session& session,int mode,const Config& config,Sink sink);
void observe(Session& session,const uint8_t report[17]);
bool hasMotion(const Session& session);
// No confirmation/no motion keeps Active with a completed FALSE query reply.
// Confirmed finish sends STOP, then APPLY only if current cfg equals snapshot.
bool finish(Session& session,bool userConfirmed,bool configValid,const Config& current,Sink sink);
// A rejected overlapping request must finish FALSE even while Start remains in flight.
void queryReply(const Session& session,bool inFlight,bool requestRejected,bool& done,bool& success);
const char* errorName(Error error);
}
