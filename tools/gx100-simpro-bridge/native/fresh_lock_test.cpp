// Windows-only timing regression; no HID, proxy DLL, GUI, or device transport.
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <cstdio>
#include <cstdint>
#include <limits>

struct Round {
    SRWLOCK lock=SRWLOCK_INIT;
    HANDLE blocked=nullptr,done=nullptr;
    ULONGLONG earlyNow=0,rawTick=0,observedTick=0,lateNow=0,oldAge=0,newAge=0;
    bool sharedAttemptBlocked=false;
};
static DWORD WINAPI reader(void* context) {
    auto& r=*static_cast<Round*>(context);
    r.earlyNow=GetTickCount64(); // Old production ordering: before waiting for the lock.
    if(TryAcquireSRWLockShared(&r.lock)) {
        ReleaseSRWLockShared(&r.lock); SetEvent(r.blocked); SetEvent(r.done); return 1;
    }
    r.sharedAttemptBlocked=true; SetEvent(r.blocked); // Proves an actual lock conflict.
    AcquireSRWLockShared(&r.lock);
    r.lateNow=GetTickCount64(); // Fixed ordering: after acquiring the shared lock.
    r.observedTick=r.rawTick;
    r.oldAge=r.earlyNow-r.observedTick;
    r.newAge=r.lateNow-r.observedTick;
    ReleaseSRWLockShared(&r.lock); SetEvent(r.done); return 0;
}
static bool runRound(unsigned index) {
    Round r;
    r.blocked=CreateEventW(nullptr,TRUE,FALSE,nullptr);
    r.done=CreateEventW(nullptr,TRUE,FALSE,nullptr);
    if(!r.blocked||!r.done) { std::printf("FAIL event creation error=%lu\n",GetLastError()); ExitProcess(2); }
    // Main acts as the synchronous ReadFile writer: it owns the exclusive lock
    // while waiting, then publishes a genuinely newer clock reading as rawTick.
    AcquireSRWLockExclusive(&r.lock);
    HANDLE thread=CreateThread(nullptr,0,reader,&r,0,nullptr);
    if(!thread) { std::printf("FAIL thread creation error=%lu\n",GetLastError()); ExitProcess(2); }
    if(WaitForSingleObject(r.blocked,5000)!=WAIT_OBJECT_0||!r.sharedAttemptBlocked) {
        std::printf("FAIL reader did not prove an exclusive/shared conflict\n"); ExitProcess(2);
    }
    ULONGLONG deadline=GetTickCount64()+2000;
    do {
        r.rawTick=GetTickCount64();
        if(r.rawTick>r.earlyNow) break;
        Sleep(1);
    } while(GetTickCount64()<deadline);
    ReleaseSRWLockExclusive(&r.lock);
    if(WaitForSingleObject(r.done,5000)!=WAIT_OBJECT_0||WaitForSingleObject(thread,5000)!=WAIT_OBJECT_0) {
        std::printf("FAIL reader did not finish after writer released the lock\n"); ExitProcess(2);
    }
    DWORD exitCode=1; GetExitCodeThread(thread,&exitCode);
    bool ordered=r.sharedAttemptBlocked&&r.earlyNow<r.rawTick&&r.observedTick==r.rawTick&&r.lateNow>=r.rawTick;
    bool oldRejected=r.oldAge>2000&&r.oldAge>std::numeric_limits<ULONGLONG>::max()-2000;
    bool fixedFresh=r.newAge<=2000;
    bool ok=exitCode==0&&ordered&&oldRejected&&fixedFresh;
    if(index<3||index==31||!ok) {
        std::printf("ROUND %u early=%llu writerRawTick=%llu acquiredNow=%llu oldAge=%llu oldFresh=%d newAge=%llu newFresh=%d %s\n",
            index+1,static_cast<unsigned long long>(r.earlyNow),static_cast<unsigned long long>(r.rawTick),
            static_cast<unsigned long long>(r.lateNow),static_cast<unsigned long long>(r.oldAge),r.oldAge<=2000,
            static_cast<unsigned long long>(r.newAge),fixedFresh,ok?"PASS":"FAIL");
    }
    CloseHandle(thread); CloseHandle(r.blocked); CloseHandle(r.done); return ok;
}
int main() {
    setvbuf(stdout,nullptr,_IONBF,0);
    unsigned passed=0;
    for(unsigned i=0;i<32;++i) if(runRound(i)) ++passed;
    std::printf("MOCK ONLY: real Windows threads/events/SRW contention and GetTickCount64; no HID/proxy/device access.\n");
    std::printf("FINAL rounds=32 old-underflow-reproduced-and-fixed-fresh=%u failures=%u\n",passed,32-passed);
    return passed==32?0:1;
}
