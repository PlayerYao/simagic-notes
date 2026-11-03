#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0602
#endif
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <hidsdi.h>
#include <setupapi.h>
#include <stddef.h>
#include <tlhelp32.h>
#include <new>
#include "calibration.h"
#include <bcrypt.h>
#include <stdio.h>
#include <string.h>
#include "bridge_api.h"

extern "C" { FARPROC g_forward[47] = {}; }
static HMODULE selfModule, realHid;
static INIT_ONCE initOnce = INIT_ONCE_STATIC_INIT;
static volatile LONG statusBits;
static wchar_t iniPath[32768], logPath[32768], fallbackLogPath[32768];
static SRWLOCK stateLock = SRWLOCK_INIT, logLock = SRWLOCK_INIT, aliasLock = SRWLOCK_INIT, preparsedLock = SRWLOCK_INIT;
static int seqUpBit = 1;
static bool syntheticFeature;
static bool calibrationEnabled, calibrationHostAuthorized;
static wchar_t calibrationConfigPath[32768];
static volatile LONG reportDiagnostics, syntheticLogged, gxIdentityLogged, capsAliasLogged;
using CreateFn = HANDLE (WINAPI*)(LPCWSTR,DWORD,DWORD,LPSECURITY_ATTRIBUTES,DWORD,DWORD,HANDLE);
using DetailFn = BOOL (WINAPI*)(HDEVINFO,PSP_DEVICE_INTERFACE_DATA,PSP_DEVICE_INTERFACE_DETAIL_DATA_W,DWORD,PDWORD,PSP_DEVINFO_DATA);
static CreateFn rawCreate = ::CreateFileW;
static DetailFn rawDetail;
static bool bootstrapInstalled;
static void** bootstrapSlot;
using ReadFn = BOOL (WINAPI*)(HANDLE,LPVOID,DWORD,LPDWORD,LPOVERLAPPED);
using WriteFn = BOOL (WINAPI*)(HANDLE,LPCVOID,DWORD,LPDWORD,LPOVERLAPPED);
using ResultFn = BOOL (WINAPI*)(HANDLE,LPOVERLAPPED,LPDWORD,BOOL);
using CloseFn = BOOL (WINAPI*)(HANDLE);
using CancelFn = BOOL (WINAPI*)(HANDLE);
using CancelExFn = BOOL (WINAPI*)(HANDLE,LPOVERLAPPED);
static ReadFn rawRead = ::ReadFile;
static WriteFn rawWrite = ::WriteFile;
static ResultFn rawResult = ::GetOverlappedResult;
static CloseFn rawClose = ::CloseHandle;
static CancelFn rawCancel = ::CancelIo;
static CancelExFn rawCancelEx = ::CancelIoEx;

template<class T> static T hid(unsigned index) { return reinterpret_cast<T>(g_forward[index]); }
static void logLine(const char* message) {
    if (!logPath[0]) return;
    DWORD saved = GetLastError();
    AcquireSRWLockExclusive(&logLock);
    HANDLE f = CreateFileW(logPath, FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE,
                           nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f == INVALID_HANDLE_VALUE && fallbackLogPath[0] && wcscmp(logPath,fallbackLogPath))
        f = CreateFileW(fallbackLogPath, FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE,
                        nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f != INVALID_HANDLE_VALUE) {
        SYSTEMTIME now; GetLocalTime(&now);
        char line[640];
        int n = _snprintf_s(line, sizeof(line), _TRUNCATE,
            "%04u-%02u-%02u %02u:%02u:%02u pid=%lu %s\r\n",
            now.wYear, now.wMonth, now.wDay, now.wHour, now.wMinute, now.wSecond,
            GetCurrentProcessId(), message);
        DWORD written;
        if (n > 0) rawWrite(f, line, (DWORD)n, &written, nullptr);
        rawClose(f);
    }
    ReleaseSRWLockExclusive(&logLock);
    SetLastError(saved);
}
static void logOnce(volatile LONG* once, const char* message) {
    if (!InterlockedExchange(once, 1)) logLine(message);
}
// Diagnostics are GX-only (call after isTarget), with a single per-process
// budget. ReadProcessMemory safely snapshots caller memory without device I/O.
static void logTargetReport(const char* operation,const void* buffer,DWORD length,bool dump) {
    DWORD saved=GetLastError();
    if (InterlockedCompareExchange(&reportDiagnostics,0,0)>=201) return;
    LONG index=InterlockedIncrement(&reportDiagnostics);
    if (index>200) {
        if (index==201) logLine("target Feature/Output diagnostics limit reached (200 per process)");
        SetLastError(saved); return;
    }
    BYTE bytes[16]={}; SIZE_T copied=0;
    DWORD wanted=length<(dump?16u:1u)?length:(dump?16u:1u);
    if (buffer && wanted) ReadProcessMemory(GetCurrentProcess(),buffer,bytes,wanted,&copied);
    char hex[16*3+1]={};
    static const char digits[]="0123456789ABCDEF";
    for (SIZE_T i=0;i<copied && i<16;i++) {
        hex[i*3]=digits[bytes[i]>>4]; hex[i*3+1]=digits[bytes[i]&15]; hex[i*3+2]=' ';
    }
    if (copied && copied<=16) hex[copied*3-1]=0;
    char id[16];
    if (copied) _snprintf_s(id,sizeof(id),_TRUNCATE,"0x%02X",bytes[0]);
    else strcpy_s(id,length?"unreadable":"none");
    char line[260];
    _snprintf_s(line,sizeof(line),_TRUNCATE,"target %s reportID=%s len=%lu%s%s",
      operation,id,length,dump?" prefix16=":"",dump?(copied?hex:"unavailable"):"");
    logLine(line); SetLastError(saved);
}
static bool enabled() { return (InterlockedCompareExchange(&statusBits,0,0) & 2) != 0; }
static bool isTarget(HANDLE h) {
    if (!enabled() || !g_forward[2]) return false;
    DWORD saved = GetLastError();
    HIDD_ATTRIBUTES a = {}; a.Size = sizeof(a);
    bool match = hid<BOOLEAN(WINAPI*)(HANDLE,PHIDD_ATTRIBUTES)>(2)(h,&a)
                 && a.VendorID == 0x04b0 && a.ProductID == 0x5750;
    SetLastError(saved);
    return match;
}
struct DeviceState {
    HANDLE handle; int mode; bool learned, lastValid, lastConflict;
    BYTE last[3]; ULONGLONG rawTick; bool rawFormatValid; BYTE raw[17]; DeviceState* next;
};
struct Pending {
    HANDLE handle; LPOVERLAPPED overlapped; BYTE* buffer; DWORD capacity; Pending* next;
};
static DeviceState* devices;
static Pending* pending;
static DeviceState* getState(HANDLE h) { // caller holds stateLock
    for (DeviceState* p=devices; p; p=p->next) if (p->handle==h) return p;
    auto* p = (DeviceState*)HeapAlloc(GetProcessHeap(),HEAP_ZERO_MEMORY,sizeof(DeviceState));
    if (!p) return nullptr;
    p->handle=h; p->next=devices; devices=p;
    logLine("target opened; initial H neutral is fallback until nonzero mode evidence");
    return p;
}
static bool transform(BYTE* b,DWORD length,int* mode) {
    if (!b || !mode || length!=17 || (*mode!=0 && *mode!=1)) return false;
    WORD bits = WORD(b[1]) | (WORD(b[2])<<8);
    unsigned gears = bits & 0x04ff;
    unsigned seq = bits & 0x0300;
    bool invalid = b[0]!=0 || b[16]>1 || (bits&0x8000) ||
        (gears && (gears&(gears-1))) || seq==0x0300 || (gears && seq);
    if (!invalid) { if (gears) *mode=0; else if (seq) *mode=1; }
    memset(b,0,length); b[0]=1;
    if (*mode==1) {
        b[2]=8;
        if (!invalid && seq) b[2] |= BYTE(1 << ((seq&0x200) ? seqUpBit : (3-seqUpBit)));
    } else if (!invalid) { b[1]=BYTE(bits&0xff); b[2]=(bits&0x400)?1:0; }
    return !invalid;
}
static void observeCalibration(const BYTE* report);
static void convertLocked(HANDLE h,BYTE* b,DWORD capacity,DWORD count) {
    if (!b || capacity<17 || count!=17 || !isTarget(h)) return;
    DeviceState* s=getState(h);
    if (!s) { // Allocation failure still emits safe neutral, never an unchecked gear.
        memset(b,0,17); b[0]=1; logLine("state allocation failed; emitted safe H neutral"); return;
    }
    s->rawTick=GetTickCount64(); s->rawFormatValid=b[0]==0 && b[16]<=1;
    memcpy(s->raw,b,17);
    if (s->rawFormatValid) observeCalibration(b);
    WORD bits=WORD(b[1])|(WORD(b[2])<<8);
    bool valid=transform(b,17,&s->mode);
    if (valid && (bits&0x07ff)) s->learned=true;
    bool changed=!s->lastValid || memcmp(s->last,b,3) || s->lastConflict!=!valid;
    if (changed) {
        char line[220];
        _snprintf_s(line,sizeof(line),_TRUNCATE,
          "input rawbits=%04x output=%02x %02x %02x mode=%s evidence=%s conflict_or_invalid=%u",
          bits,b[0],b[1],b[2],s->mode?"seq":"H",s->learned?"learned":"initial-fallback",!valid);
        logLine(line);
        memcpy(s->last,b,3); s->lastValid=true; s->lastConflict=!valid;
    }
}
static Pending** findPending(HANDLE h,LPOVERLAPPED ov) {
    Pending** p=&pending;
    while (*p && ((*p)->handle!=h || (*p)->overlapped!=ov)) p=&(*p)->next;
    return p;
}
static void removePending(Pending** link) {
    Pending* p=*link; *link=p->next; HeapFree(GetProcessHeap(),0,p);
}
extern "C" void EnsureInitialized();
struct PathAlias {
    PathAlias* next; wchar_t* real; wchar_t* alias; volatile LONG openedLogged;
};
static PathAlias* aliases;
static wchar_t lowerAscii(wchar_t c) { return c>=L'A' && c<=L'Z'?c+32:c; }
static bool wideEqual(const wchar_t* a,const wchar_t* b) {
    while (*a && lowerAscii(*a)==lowerAscii(*b)) { ++a; ++b; }
    return lowerAscii(*a)==lowerAscii(*b);
}
static bool widePrefix(const wchar_t* a,const wchar_t* b) {
    while (*b) { if (lowerAscii(*a++)!=lowerAscii(*b++)) return false; }
    return true;
}
static PathAlias* getPathAlias(const wchar_t* real,SIZE_T length) {
    // Actual Windows HID symbolic path, not an arbitrary substring or DS8X path.
    static const wchar_t prefix[]=LR"(\\?\hid#vid_04b0&pid_5750)";
    if (length<sizeof(prefix)/sizeof(wchar_t)-1 || !widePrefix(real,prefix)) return nullptr;
    wchar_t boundary=real[sizeof(prefix)/sizeof(wchar_t)-1];
    if (boundary!=L'&' && boundary!=L'#') return nullptr;
    AcquireSRWLockShared(&aliasLock);
    PathAlias* existing=aliases;
    while (existing && !wideEqual(existing->real,real)) existing=existing->next;
    ReleaseSRWLockShared(&aliasLock);
    if (existing) return existing;
    // Confirm the exact physical interface with genuine HID, access=0, no reports.
    HANDLE h=rawCreate(real,0,FILE_SHARE_READ|FILE_SHARE_WRITE,nullptr,OPEN_EXISTING,0,nullptr);
    if (h==INVALID_HANDLE_VALUE) return nullptr;
    bool target=isTarget(h); rawClose(h);
    if (!target) return nullptr;
    SIZE_T bytes=sizeof(PathAlias)+(length+1)*sizeof(wchar_t)*2;
    auto* entry=(PathAlias*)HeapAlloc(GetProcessHeap(),HEAP_ZERO_MEMORY,bytes);
    if (!entry) return nullptr;
    entry->real=(wchar_t*)(entry+1); entry->alias=entry->real+length+1;
    memcpy(entry->real,real,(length+1)*sizeof(wchar_t));
    memcpy(entry->alias,real,(length+1)*sizeof(wchar_t));
    // Equal-length VID/PID substitution, preserving the complete instance suffix.
    memcpy(entry->alias+8+4,L"0483",4*sizeof(wchar_t));
    memcpy(entry->alias+8+13,L"0531",4*sizeof(wchar_t));
    // Refuse aliases which already resolve, including a genuine DS8X collision.
    HANDLE collision=rawCreate(entry->alias,0,FILE_SHARE_READ|FILE_SHARE_WRITE,nullptr,OPEN_EXISTING,0,nullptr);
    DWORD collisionError=GetLastError();
    if (collision!=INVALID_HANDLE_VALUE) rawClose(collision);
    if (collision!=INVALID_HANDLE_VALUE || (collisionError!=ERROR_FILE_NOT_FOUND &&
        collisionError!=ERROR_PATH_NOT_FOUND && collisionError!=ERROR_INVALID_NAME)) {
        logLine("GX path alias refused: alias exists or its absence could not be established");
        HeapFree(GetProcessHeap(),0,entry); return nullptr;
    }
    AcquireSRWLockExclusive(&aliasLock);
    existing=aliases;
    while (existing && !wideEqual(existing->real,real)) existing=existing->next;
    if (!existing) { entry->next=aliases; aliases=entry; }
    ReleaseSRWLockExclusive(&aliasLock);
    if (existing) { HeapFree(GetProcessHeap(),0,entry); return existing; }
    logLine("exact GX HID path alias published: VID_04B0&PID_5750 -> VID_0483&PID_0531; instance suffix retained");
    return entry; // Entries remain valid until this process exits.
}
extern "C" BOOL WINAPI BridgeSetupDiDetail(HDEVINFO info,PSP_DEVICE_INTERFACE_DATA data,
    PSP_DEVICE_INTERFACE_DETAIL_DATA_W detail,DWORD size,PDWORD required,PSP_DEVINFO_DATA devInfo) {
    EnsureInitialized();
    BOOL ok=rawDetail(info,data,detail,size,required,devInfo); DWORD error=GetLastError();
    if (ok && enabled() && detail && size>offsetof(SP_DEVICE_INTERFACE_DETAIL_DATA_W,DevicePath)) {
        SIZE_T capacity=(size-offsetof(SP_DEVICE_INTERFACE_DETAIL_DATA_W,DevicePath))/sizeof(wchar_t);
        SIZE_T length=0; while (length<capacity && detail->DevicePath[length]) ++length;
        if (length<capacity) {
            PathAlias* entry=getPathAlias(detail->DevicePath,length);
            if (entry) memcpy(detail->DevicePath,entry->alias,(length+1)*sizeof(wchar_t));
        }
    }
    SetLastError(error); return ok;
}
extern "C" HANDLE WINAPI BridgeCreateFileW(LPCWSTR name,DWORD access,DWORD sharing,
    LPSECURITY_ATTRIBUTES security,DWORD creation,DWORD flags,HANDLE templateFile) {
    const wchar_t* real=name; PathAlias* match=nullptr;
    if (enabled() && name) {
        AcquireSRWLockShared(&aliasLock);
        for (PathAlias* p=aliases;p;p=p->next) if (wideEqual(p->alias,name)) { match=p; real=p->real; break; }
        ReleaseSRWLockShared(&aliasLock);
    }
    HANDLE h=rawCreate(real,access,sharing,security,creation,flags,templateFile); DWORD error=GetLastError();
    if (match && !InterlockedExchange(&match->openedLogged,1)) {
        char message[200]; _snprintf_s(message,sizeof(message),_TRUNCATE,
          "CreateFileW exact GX alias reversed: success=%u error=%lu access=0x%lx flags=0x%lx",
          h!=INVALID_HANDLE_VALUE,h==INVALID_HANDLE_VALUE?error:0,access,flags);
        logLine(message);
    }
    SetLastError(error); return h;
}
extern "C" BOOL WINAPI BridgeReadFile(HANDLE h,LPVOID b,DWORD n,LPDWORD done,LPOVERLAPPED ov) {
    if (!isTarget(h)) return rawRead(h,b,n,done,ov);
    if (!ov) {
        BOOL ok=rawRead(h,b,n,done,nullptr); DWORD error=GetLastError();
        if (ok && done) {
            AcquireSRWLockExclusive(&stateLock); convertLocked(h,(BYTE*)b,n,*done); ReleaseSRWLockExclusive(&stateLock);
        }
        SetLastError(error); return ok;
    }
    Pending* node = nullptr;
    if (ov) {
        node=(Pending*)HeapAlloc(GetProcessHeap(),0,sizeof(Pending));
        if (!node) { SetLastError(ERROR_NOT_ENOUGH_MEMORY); return FALSE; }
    }
    AcquireSRWLockExclusive(&stateLock);
    if (ov && *findPending(h,ov)) {
        ReleaseSRWLockExclusive(&stateLock); HeapFree(GetProcessHeap(),0,node);
        logLine("duplicate outstanding OVERLAPPED refused"); SetLastError(ERROR_INVALID_PARAMETER); return FALSE;
    }
    // Lock spans submission+registration: a completing thread cannot miss registration.
    BOOL ok=rawRead(h,b,n,done,ov); DWORD error=GetLastError();
    if (ok) {
        DWORD bytes=done?*done:0;
        if (ov && !done) { DWORD actual=0; if (rawResult(h,ov,&actual,FALSE)) bytes=actual; }
        convertLocked(h,(BYTE*)b,n,bytes);
    } else if (ov && error==ERROR_IO_PENDING) {
        *node={h,ov,(BYTE*)b,n,pending}; pending=node; node=nullptr;
    }
    ReleaseSRWLockExclusive(&stateLock);
    if (node) HeapFree(GetProcessHeap(),0,node);
    SetLastError(error); return ok;
}
extern "C" BOOL WINAPI BridgeGetOverlappedResult(HANDLE h,LPOVERLAPPED ov,LPDWORD done,BOOL wait) {
    // Never hold the state lock while waiting: CloseHandle/CancelIo must remain possible.
    BOOL ok=rawResult(h,ov,done,wait); DWORD error=GetLastError();
    AcquireSRWLockExclusive(&stateLock);
    Pending** p=findPending(h,ov);
    if (*p && (ok || error!=ERROR_IO_INCOMPLETE)) {
        if (ok && done) convertLocked(h,(*p)->buffer,(*p)->capacity,*done);
        removePending(p); // failed/cancelled completions never touch caller's buffer
    }
    ReleaseSRWLockExclusive(&stateLock);
    SetLastError(error); return ok;
}
extern "C" BOOL WINAPI BridgeCloseHandle(HANDLE h) {
    AcquireSRWLockExclusive(&stateLock);
    BOOL ok=rawClose(h); DWORD error=GetLastError();
    if (ok) {
        Pending** p=&pending;
        while (*p) { if ((*p)->handle==h) removePending(p); else p=&(*p)->next; }
        DeviceState** d=&devices;
        while (*d) { if ((*d)->handle==h) { auto* old=*d; *d=old->next; HeapFree(GetProcessHeap(),0,old); }
                     else d=&(*d)->next; }
    }
    ReleaseSRWLockExclusive(&stateLock); SetLastError(error); return ok;
}
extern "C" BOOL WINAPI BridgeWriteFile(HANDLE h,LPCVOID b,DWORD n,LPDWORD done,LPOVERLAPPED ov) {
    if (!isTarget(h)) return rawWrite(h,b,n,done,ov);
    if (done) *done=0;
    logTargetReport("WriteFile BLOCKED",b,n,true);
    SetLastError(ERROR_NOT_SUPPORTED); return FALSE;
}
extern "C" BOOL WINAPI BridgeCancelIo(HANDLE h) { return rawCancel(h); }
extern "C" BOOL WINAPI BridgeCancelIoEx(HANDLE h,LPOVERLAPPED ov) { return rawCancelEx(h,ov); }

extern "C" void EnsureInitialized();
struct TrackedPreparsed {
    PHIDP_PREPARSED_DATA data; TrackedPreparsed* next;
};
static TrackedPreparsed* trackedPreparsed;
extern "C" BOOLEAN WINAPI BridgeGetPreparsedData(HANDLE h,PHIDP_PREPARSED_DATA* data) {
    EnsureInitialized();
    BOOLEAN ok=hid<BOOLEAN(WINAPI*)(HANDLE,PHIDP_PREPARSED_DATA*)>(12)(h,data); DWORD error=GetLastError();
    if (ok && data && *data && isTarget(h)) {
        AcquireSRWLockExclusive(&preparsedLock);
        TrackedPreparsed* found=trackedPreparsed;
        while (found && found->data!=*data) found=found->next;
        if (!found) {
            auto* item=(TrackedPreparsed*)HeapAlloc(GetProcessHeap(),0,sizeof(TrackedPreparsed));
            if (item) { *item={*data,trackedPreparsed}; trackedPreparsed=item; }
            else logLine("GX preparsed tracking allocation failed; real caps retained");
        }
        ReleaseSRWLockExclusive(&preparsedLock);
    }
    SetLastError(error); return ok;
}
extern "C" BOOLEAN WINAPI BridgeFreePreparsedData(PHIDP_PREPARSED_DATA data) {
    EnsureInitialized();
    if (!enabled()) return hid<BOOLEAN(WINAPI*)(PHIDP_PREPARSED_DATA)>(1)(data);
    AcquireSRWLockExclusive(&preparsedLock);
    BOOLEAN ok=hid<BOOLEAN(WINAPI*)(PHIDP_PREPARSED_DATA)>(1)(data); DWORD error=GetLastError();
    if (ok) {
        TrackedPreparsed** p=&trackedPreparsed;
        while (*p && (*p)->data!=data) p=&(*p)->next;
        if (*p) { auto* old=*p; *p=old->next; HeapFree(GetProcessHeap(),0,old); }
    }
    ReleaseSRWLockExclusive(&preparsedLock); SetLastError(error); return ok;
}
extern "C" NTSTATUS WINAPI BridgeGetCaps(PHIDP_PREPARSED_DATA data,PHIDP_CAPS caps) {
    EnsureInitialized();
    if (!enabled()) return hid<NTSTATUS(WINAPI*)(PHIDP_PREPARSED_DATA,PHIDP_CAPS)>(22)(data,caps);
    AcquireSRWLockShared(&preparsedLock);
    TrackedPreparsed* found=trackedPreparsed;
    while (found && found->data!=data) found=found->next;
    NTSTATUS result=hid<NTSTATUS(WINAPI*)(PHIDP_PREPARSED_DATA,PHIDP_CAPS)>(22)(data,caps); DWORD error=GetLastError();
    bool changed=result==HIDP_STATUS_SUCCESS && caps && found;
    if (changed) caps->FeatureReportByteLength=64;
    ReleaseSRWLockShared(&preparsedLock);
    if (changed) logOnce(&capsAliasLogged,"GX tracked preparsed caps: proxy Feature=64; genuine input/output lengths retained; direct system caps unchanged");
    SetLastError(error); return result;
}
extern "C" BOOLEAN WINAPI BridgeGetAttributes(HANDLE h,PHIDD_ATTRIBUTES a) {
    EnsureInitialized();
    BOOLEAN ok=hid<BOOLEAN(WINAPI*)(HANDLE,PHIDD_ATTRIBUTES)>(2)(h,a); DWORD error=GetLastError();
    if (ok && a && a->VendorID==0x04b0 && a->ProductID==0x5750) {
        bool active=enabled();
        if (active) { a->VendorID=0x0483; a->ProductID=0x0531; }
        if (!InterlockedExchange(&gxIdentityLogged,1)) {
            char message[180];
            _snprintf_s(message,sizeof(message),_TRUNCATE,
              "GetAttributes first real GX real=04B0:5750 returned=%04X:%04X enabled=%u status=0x%lx",
              a->VendorID,a->ProductID,active,(DWORD)InterlockedCompareExchange(&statusBits,0,0));
            logLine(message);
        }
    }
    SetLastError(error); return ok;
}
extern "C" BOOLEAN WINAPI BridgeGetProductString(HANDLE h,PVOID b,ULONG n) {
    EnsureInitialized();
    if (!isTarget(h)) return hid<BOOLEAN(WINAPI*)(HANDLE,PVOID,ULONG)>(13)(h,b,n);
    static const wchar_t product[]=L"DS-8X";
    if (!b || n<sizeof(product)) { SetLastError(ERROR_INSUFFICIENT_BUFFER); return FALSE; }
    memcpy(b,product,sizeof(product)); return TRUE;
}
extern "C" BOOLEAN WINAPI BridgeGetInputReport(HANDLE h,PVOID b,ULONG n) {
    EnsureInitialized(); bool target=isTarget(h);
    BOOLEAN ok=hid<BOOLEAN(WINAPI*)(HANDLE,PVOID,ULONG)>(7)(h,b,n); DWORD error=GetLastError();
    if (ok && target) { AcquireSRWLockExclusive(&stateLock); convertLocked(h,(BYTE*)b,n,17); ReleaseSRWLockExclusive(&stateLock); }
    SetLastError(error); return ok;
}
extern "C" BOOLEAN WINAPI BridgeGetFeature(HANDLE h,PVOID b,ULONG n) {
    EnsureInitialized();
    if (!isTarget(h)) return hid<BOOLEAN(WINAPI*)(HANDLE,PVOID,ULONG)>(4)(h,b,n);
    if (syntheticFeature && b && n>=4 && ((BYTE*)b)[0]==0xf1) {
        logTargetReport("GetFeature request synthetic-experimental",b,n,false);
        memset(b,0,n); ((BYTE*)b)[0]=0xf1; ((BYTE*)b)[1]=1; ((BYTE*)b)[2]=1;
        logOnce(&syntheticLogged,"feature F1 synthetic-experimental reply; version semantics unverified"); return TRUE;
    }
    logTargetReport("GetFeature request REFUSED",b,n,false);
    SetLastError(ERROR_NOT_SUPPORTED); return FALSE;
}
extern "C" BOOLEAN WINAPI BridgeSetFeature(HANDLE h,PVOID b,ULONG n) {
    EnsureInitialized();
    if (!isTarget(h)) return hid<BOOLEAN(WINAPI*)(HANDLE,PVOID,ULONG)>(17)(h,b,n);
    logTargetReport("SetFeature BLOCKED",b,n,true);
    SetLastError(ERROR_NOT_SUPPORTED); return FALSE;
}
extern "C" BOOLEAN WINAPI BridgeSetOutputReport(HANDLE h,PVOID b,ULONG n) {
    EnsureInitialized();
    if (!isTarget(h)) return hid<BOOLEAN(WINAPI*)(HANDLE,PVOID,ULONG)>(19)(h,b,n);
    logTargetReport("SetOutputReport BLOCKED",b,n,true);
    SetLastError(ERROR_NOT_SUPPORTED); return FALSE;
}

#include "calibration_native.h"

static bool hashExecutable(const wchar_t* path,char* hex) {
    BCRYPT_ALG_HANDLE alg=nullptr; BCRYPT_HASH_HANDLE hash=nullptr;
    HANDLE f=INVALID_HANDLE_VALUE; bool ok=false; BYTE digest[32], buffer[65536];
    if (BCryptOpenAlgorithmProvider(&alg,BCRYPT_SHA256_ALGORITHM,nullptr,0)<0) goto end;
    if (BCryptCreateHash(alg,&hash,nullptr,0,nullptr,0,0)<0) goto end;
    f=CreateFileW(path,GENERIC_READ,FILE_SHARE_READ|FILE_SHARE_WRITE|FILE_SHARE_DELETE,
                  nullptr,OPEN_EXISTING,FILE_FLAG_SEQUENTIAL_SCAN,nullptr);
    if (f==INVALID_HANDLE_VALUE) goto end;
    for (;;) {
        DWORD count;
        if (!rawRead(f,buffer,sizeof(buffer),&count,nullptr)) goto end;
        if (!count) break;
        if (BCryptHashData(hash,buffer,count,0)<0) goto end;
    }
    if (BCryptFinishHash(hash,digest,sizeof(digest),0)<0) goto end;
    for (unsigned i=0;i<32;i++) { hex[i*2]="0123456789abcdef"[digest[i]>>4]; hex[i*2+1]="0123456789abcdef"[digest[i]&15]; }
    hex[64]=0; ok=true;
end:
    if (f!=INVALID_HANDLE_VALUE) rawClose(f);
    if (hash) BCryptDestroyHash(hash);
    if (alg) BCryptCloseAlgorithmProvider(alg,0);
    return ok;
}
struct IATHook { const char* name; void* replacement; unsigned bit; };
static unsigned patchImports() {
    BYTE* base=(BYTE*)GetModuleHandleW(nullptr);
    auto* dos=(IMAGE_DOS_HEADER*)base;
    if (!base || dos->e_magic!=IMAGE_DOS_SIGNATURE || dos->e_lfanew<0) return 0;
    auto* nt=(IMAGE_NT_HEADERS64*)(base+dos->e_lfanew);
    if (nt->Signature!=IMAGE_NT_SIGNATURE || nt->OptionalHeader.Magic!=IMAGE_NT_OPTIONAL_HDR64_MAGIC) return 0;
    DWORD size=nt->OptionalHeader.SizeOfImage;
    auto range=[size](DWORD r,SIZE_T n){return r<size && n<=size-r;};
    auto dir=nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
    if (!range(dir.VirtualAddress,sizeof(IMAGE_IMPORT_DESCRIPTOR))) return 0;
    IATHook hooks[]={
        {"ReadFile",(void*)BridgeReadFile,1},{"GetOverlappedResult",(void*)BridgeGetOverlappedResult,2},
        {"CloseHandle",(void*)BridgeCloseHandle,4},{"WriteFile",(void*)BridgeWriteFile,8},
        {"CancelIo",(void*)BridgeCancelIo,16},{"CancelIoEx",(void*)BridgeCancelIoEx,32},
        {"CreateFileW",(void*)BridgeCreateFileW,64}};
    unsigned found=0;
    for (DWORD off=dir.VirtualAddress;range(off,sizeof(IMAGE_IMPORT_DESCRIPTOR));off+=sizeof(IMAGE_IMPORT_DESCRIPTOR)) {
        auto* desc=(IMAGE_IMPORT_DESCRIPTOR*)(base+off);
        if (!desc->Name) break;
        if (!range(desc->Name,13) || _stricmp((char*)base+desc->Name,"KERNEL32.dll")) continue;
        if (!desc->OriginalFirstThunk) continue;
        for (DWORD index=0;;index++) {
            ULONGLONG look=(ULONGLONG)desc->OriginalFirstThunk+index*sizeof(IMAGE_THUNK_DATA64);
            ULONGLONG slot=(ULONGLONG)desc->FirstThunk+index*sizeof(IMAGE_THUNK_DATA64);
            if (look>MAXDWORD || slot>MAXDWORD || !range((DWORD)look,8) || !range((DWORD)slot,8)) break;
            auto* nameThunk=(IMAGE_THUNK_DATA64*)(base+look);
            if (!nameThunk->u1.AddressOfData) break;
            if (IMAGE_SNAP_BY_ORDINAL64(nameThunk->u1.Ordinal)) continue;
            ULONGLONG rva=nameThunk->u1.AddressOfData;
            if (rva>MAXDWORD || !range((DWORD)rva,64)) continue;
            char* name=(char*)((IMAGE_IMPORT_BY_NAME*)(base+rva))->Name;
            for (auto& hook:hooks) if (!strcmp(name,hook.name)) {
                DWORD old;
                void** address=(void**)(base+slot);
                if (VirtualProtect(address,sizeof(void*),PAGE_READWRITE,&old)) {
                    InterlockedExchangePointer(address,hook.replacement);
                    DWORD ignored; VirtualProtect(address,sizeof(void*),old,&ignored);
                    found|=hook.bit;
                }
            }
        }
    }
    return found;
}
static ULONGLONG WINAPI missingExport() { SetLastError(ERROR_PROC_NOT_FOUND); return 0; }
static BOOL CALLBACK initialize(PINIT_ONCE,PVOID,PVOID*) {
    wchar_t path[32768]; DWORD n=GetModuleFileNameW(selfModule,path,32768);
    if (n && n<32768) {
        wchar_t* slash=wcsrchr(path,L'\\'); if (slash) slash[1]=0; else path[0]=0;
        if (wcslen(path)+18<32768) {
            wcscpy_s(iniPath,path); wcscat_s(iniPath,L"GX100Bridge.ini");
            wcscpy_s(fallbackLogPath,path); wcscat_s(fallbackLogPath,L"GX100Bridge.log");
            wcscpy_s(logPath,fallbackLogPath);
        }
    }
    DWORD logError=0; bool userLog=false;
    wchar_t userDirectory[32768];
    DWORD userLength=GetEnvironmentVariableW(L"LOCALAPPDATA",userDirectory,32768);
    if (userLength && userLength+40<32768) {
        wcscat_s(userDirectory,L"\\GX100SimProBridge");
        bool directory=CreateDirectoryW(userDirectory,nullptr)!=FALSE;
        if (!directory) {
            logError=GetLastError();
            DWORD attrs=GetFileAttributesW(userDirectory);
            directory=attrs!=INVALID_FILE_ATTRIBUTES && (attrs&FILE_ATTRIBUTE_DIRECTORY);
        }
        if (directory) {
            wcscat_s(userDirectory,L"\\GX100Bridge.log");
            HANDLE test=CreateFileW(userDirectory,FILE_APPEND_DATA,FILE_SHARE_READ|FILE_SHARE_WRITE,
                                    nullptr,OPEN_ALWAYS,FILE_ATTRIBUTE_NORMAL,nullptr);
            if (test!=INVALID_HANDLE_VALUE) {
                rawClose(test); wcscpy_s(logPath,userDirectory); userLog=true; logError=0;
            } else logError=GetLastError();
        }
    } else logError=userLength?ERROR_FILENAME_EXCED_RANGE:GetLastError();
    wchar_t exe[32768]; DWORD exeLength=GetModuleFileNameW(nullptr,exe,32768);
    bool hostValid=exeLength && exeLength<32768;
    const wchar_t* name=hostValid?wcsrchr(exe,L'\\'):nullptr;
    name=hostValid?(name?name+1:exe):L"<unavailable>";
    bool child=wcsstr(GetCommandLineW(),L"--type=")!=nullptr;
    char hostName[260]="<unavailable>";
    WideCharToMultiByte(CP_UTF8,0,name,-1,hostName,sizeof(hostName),nullptr,nullptr);
    char entry[440];
    _snprintf_s(entry,sizeof(entry),_TRUNCATE,
      "initialize host=%s child_type=%u bootstrap=%u log=%s local_log_error=%lu",
      hostName,child,bootstrapInstalled,userLog?"LOCALAPPDATA\\GX100SimProBridge":"DLL-fallback",logError);
    logLine(entry);
    wchar_t system[32768]; n=GetSystemDirectoryW(system,32768);
    if (n && n+9<32768) { wcscat_s(system,L"\\hid.dll"); realHid=LoadLibraryExW(system,nullptr,LOAD_LIBRARY_SEARCH_SYSTEM32); }
    static const char* names[]={
        "HidD_FlushQueue",
        "HidD_FreePreparsedData",
        "HidD_GetAttributes",
        "HidD_GetConfiguration",
        "HidD_GetFeature",
        "HidD_GetHidGuid",
        "HidD_GetIndexedString",
        "HidD_GetInputReport",
        "HidD_GetManufacturerString",
        "HidD_GetMsGenreDescriptor",
        "HidD_GetNumInputBuffers",
        "HidD_GetPhysicalDescriptor",
        "HidD_GetPreparsedData",
        "HidD_GetProductString",
        "HidD_GetSerialNumberString",
        "HidD_Hello",
        "HidD_SetConfiguration",
        "HidD_SetFeature",
        "HidD_SetNumInputBuffers",
        "HidD_SetOutputReport",
        "HidP_GetButtonArray",
        "HidP_GetButtonCaps",
        "HidP_GetCaps",
        "HidP_GetData",
        "HidP_GetExtendedAttributes",
        "HidP_GetLinkCollectionNodes",
        "HidP_GetScaledUsageValue",
        "HidP_GetSpecificButtonCaps",
        "HidP_GetSpecificValueCaps",
        "HidP_GetUsageValue",
        "HidP_GetUsageValueArray",
        "HidP_GetUsages",
        "HidP_GetUsagesEx",
        "HidP_GetValueCaps",
        "HidP_GetVersionInternal",
        "HidP_InitializeReportForID",
        "HidP_MaxDataListLength",
        "HidP_MaxUsageListLength",
        "HidP_SetButtonArray",
        "HidP_SetData",
        "HidP_SetScaledUsageValue",
        "HidP_SetUsageValue",
        "HidP_SetUsageValueArray",
        "HidP_SetUsages",
        "HidP_TranslateUsagesToI8042ScanCodes",
        "HidP_UnsetUsages",
        "HidP_UsageListDifference",
    };
    bool complete=realHid!=nullptr;
    for (unsigned i=0;i<47;i++) {
        g_forward[i]=realHid?GetProcAddress(realHid,names[i]):nullptr;
        if (!g_forward[i]) { complete=false; g_forward[i]=(FARPROC)missingExport; }
    }
    InterlockedOr(&statusBits,1);
    if (!complete) { logLine("ERROR system HID load/exports incomplete; host disabled"); return TRUE; }
    seqUpBit=GetPrivateProfileIntW(L"Bridge",L"SeqUpBit",1,iniPath);
    if (seqUpBit!=1 && seqUpBit!=2) { seqUpBit=1; logLine("invalid SeqUpBit; using experimental candidate 1"); }
    syntheticFeature=GetPrivateProfileIntW(L"Bridge",L"EnableSyntheticFeature",0,iniPath)==1;
    calibrationEnabled=GetPrivateProfileIntW(L"Bridge",L"EnableCalibration",0,iniPath)==1;
    GetPrivateProfileStringW(L"Bridge",L"GXConfigPath",L"C:\\临时文件\\GX100\\_internal\\res\\cfg.ini",
                            calibrationConfigPath,32768,iniPath);
    if (!hostValid) { logLine("host path unavailable; passthrough"); return TRUE; }
    bool allow=false;
    char digest[65]={};
    if (!_wcsicmp(name,L"simpro3.exe")) {
        bool hashMatches=hashExecutable(exe,digest) && !strcmp(digest,
          "ce7756c8545b36fc2f061aef56d4d8f4e6ec491976c1b9a9df710604807ac5d0");
        allow=!child && hashMatches; calibrationHostAuthorized=allow;
        char message[180]; _snprintf_s(message,sizeof(message),_TRUNCATE,
          "SimPro SHA256=%s host=%s",digest[0]?digest:"unavailable",allow?"authorized":"passthrough"); logLine(message);
    } else if (!child && !_wcsicmp(name,L"gxbridge-probe.exe") &&
               GetPrivateProfileIntW(L"Bridge",L"AllowProbe",0,iniPath)==1) {
        allow=true; logLine("explicit AllowProbe host enabled");
    }
    if (!allow) {
        logLine(bootstrapInstalled?"unrecognized host: HID passthrough, bootstrap thunk is transparent; runtime IAT not installed":
                                  "unrecognized/child host: complete HID passthrough, no IAT patches");
        return TRUE;
    }
    // IAT references outlive a caller's FreeLibrary; keep this DLL loaded until
    // this process exits. This creates no independent process or resident service.
    HMODULE pinned;
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS|GET_MODULE_HANDLE_EX_FLAG_PIN,
                           (LPCWSTR)&EnsureInitialized,&pinned)) {
        logLine("module pin failed; host disabled, no IAT patches"); return TRUE;
    }
    unsigned hooks=patchImports();
    char message[220]; _snprintf_s(message,sizeof(message),_TRUNCATE,"main-module IAT mask=0x%02x; required=0x4f",hooks); logLine(message);
    if ((hooks&0x4f)!=0x4f) { logLine("required IAT hook missing: compatibility disabled, HID passthrough"); return TRUE; }
    InterlockedOr(&statusBits,2|4);
    if (calibrationHostAuthorized && calibrationEnabled) {
        if (!installCalibrationHooks()) {
            InterlockedAnd(&statusBits,~2L);
            logLine("GX compatibility disabled: requested calibration hooks could not all be installed safely");
        }
    }
    else logLine("native calibration disabled (default off; probe hosts can never use physical transport)");
    _snprintf_s(message,sizeof(message),_TRUNCATE,
      "input bridge enabled=%u; ordinary target writes blocked; identity 04B0:5750 -> 0483:0531; product DS-8X experimental; SeqUpBit=%d experimental; synthetic=%u",
      enabled(),seqUpBit,syntheticFeature); logLine(message);
    logLine("real HID preparsed bytes retained: input/output lengths physical; tracked GX proxy caps advertise Feature64; no firmware emulation");
    return TRUE;
}
extern "C" void EnsureInitialized() {
    DWORD saved=GetLastError(); InitOnceExecuteOnce(&initOnce,initialize,nullptr,nullptr); SetLastError(saved);
}
extern "C" DWORD WINAPI GXBridge_GetStatus() { EnsureInitialized(); return (DWORD)InterlockedCompareExchange(&statusBits,0,0); }
extern "C" BOOL WINAPI GXBridge_TestTransform(BYTE* b,DWORD length,int* mode) {
    EnsureInitialized(); return transform(b,length,mode)?TRUE:FALSE;
}
static bool asciiEqual(const char* a,const char* b) {
    while (*a && lowerAscii((BYTE)*a)==lowerAscii((BYTE)*b)) { ++a; ++b; }
    return lowerAscii((BYTE)*a)==lowerAscii((BYTE)*b);
}
static void installBootstrap() {
    wchar_t host[32768]; DWORD length=GetModuleFileNameW(nullptr,host,32768);
    if (!length || length>=32768) return;
    const wchar_t* name=host;
    for (const wchar_t* p=host;*p;++p) if (*p==L'\\' || *p==L'/') name=p+1;
    bool simpro=wideEqual(name,L"simpro3.exe"), probe=wideEqual(name,L"gxbridge-probe.exe");
    if (!simpro && !probe) return;
    const wchar_t* command=GetCommandLineW();
    for (const wchar_t* p=command;*p;++p) if (widePrefix(p,L"--type=")) return;
    BYTE* base=(BYTE*)GetModuleHandleW(nullptr);
    auto* dos=(IMAGE_DOS_HEADER*)base;
    if (!base || dos->e_magic!=IMAGE_DOS_SIGNATURE || dos->e_lfanew<0) return;
    auto* nt=(IMAGE_NT_HEADERS64*)(base+dos->e_lfanew);
    if (nt->Signature!=IMAGE_NT_SIGNATURE || nt->OptionalHeader.Magic!=IMAGE_NT_OPTIONAL_HDR64_MAGIC) return;
    if (simpro && (nt->FileHeader.TimeDateStamp!=0x6ae2adf4 ||
        nt->OptionalHeader.SizeOfImage!=0x1d7f000 || nt->OptionalHeader.AddressOfEntryPoint!=0x10d7ae0 ||
        nt->OptionalHeader.CheckSum!=0x1c3abe8)) return;
    DWORD size=nt->OptionalHeader.SizeOfImage;
    auto range=[size](DWORD r,SIZE_T n){return r<size && n<=size-r;};
    auto dir=nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
    if (!dir.VirtualAddress || !range(dir.VirtualAddress,sizeof(IMAGE_IMPORT_DESCRIPTOR))) return;
    for (DWORD off=dir.VirtualAddress;range(off,sizeof(IMAGE_IMPORT_DESCRIPTOR));off+=sizeof(IMAGE_IMPORT_DESCRIPTOR)) {
        auto* desc=(IMAGE_IMPORT_DESCRIPTOR*)(base+off);
        if (!desc->Name) break;
        if (!range(desc->Name,13) || !asciiEqual((char*)base+desc->Name,"SETUPAPI.dll") || !desc->OriginalFirstThunk) continue;
        for (DWORD i=0;;i++) {
            ULONGLONG look=(ULONGLONG)desc->OriginalFirstThunk+i*8,slot=(ULONGLONG)desc->FirstThunk+i*8;
            if (look>MAXDWORD || slot>MAXDWORD || !range((DWORD)look,8) || !range((DWORD)slot,8)) break;
            ULONGLONG symbol=((IMAGE_THUNK_DATA64*)(base+look))->u1.AddressOfData;
            if (!symbol) break;
            if (IMAGE_SNAP_BY_ORDINAL64(symbol) || symbol>MAXDWORD || !range((DWORD)symbol,64)) continue;
            const char* function=(char*)((IMAGE_IMPORT_BY_NAME*)(base+symbol))->Name;
            if (!asciiEqual(function,"SetupDiGetDeviceInterfaceDetailW")) continue;
            void** address=(void**)(base+slot); DWORD protection;
            if (!VirtualProtect(address,sizeof(void*),PAGE_READWRITE,&protection)) return;
            rawDetail=(DetailFn)*address; bootstrapSlot=address;
            InterlockedExchangePointer(address,(void*)BridgeSetupDiDetail);
            DWORD ignored; VirtualProtect(address,sizeof(void*),protection,&ignored);
            bootstrapInstalled=true; return;
        }
    }
}
static void restoreBootstrap() {
    if (!bootstrapSlot || *bootstrapSlot!=(void*)BridgeSetupDiDetail) return;
    DWORD protection;
    if (VirtualProtect(bootstrapSlot,sizeof(void*),PAGE_READWRITE,&protection)) {
        InterlockedCompareExchangePointer(bootstrapSlot,(void*)rawDetail,(void*)BridgeSetupDiDetail);
        DWORD ignored; VirtualProtect(bootstrapSlot,sizeof(void*),protection,&ignored);
    }
}
extern "C" BOOL WINAPI DllMain(HINSTANCE instance,DWORD reason,LPVOID reserved) {
    if (reason==DLL_PROCESS_ATTACH) {
        selfModule=instance; DisableThreadLibraryCalls(instance);
        // Bootstrap only: no LoadLibrary, hashing, file I/O, logging, locks or waits.
        installBootstrap();
    } else if (reason==DLL_PROCESS_DETACH && !reserved) {
        // Dynamic unload before authorization: undo the bootstrap-only reference.
        restoreBootstrap();
    }
    return TRUE;
}
