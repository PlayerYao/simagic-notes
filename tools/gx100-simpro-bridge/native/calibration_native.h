// Included by bridge.cpp: native integration stays private to the proxy DLL.
static constexpr uint64_t gxNativeUuid=0x05010000;
using CalControlFn=int32_t(WINAPI*)(void*,uint64_t);
using CalQueryFn=bool(WINAPI*)(void*,uint64_t,bool*,bool*,bool*);
using CalFlagFn=bool(WINAPI*)(void*,uint64_t);
static CalControlFn originalCalStart,originalCalStop;
static CalQueryFn originalCalQuery;
static CalFlagFn originalFlagStart,originalFlagStop;
static bool calibrationHooksReady;
static SRWLOCK calibrationLock=SRWLOCK_INIT;
static volatile LONG calibrationBusy;
static GXCal::Session calibrationSession;
static void* calibrationConn;
static bool calibrationClaimed,calibrationInFlight;
static DWORD calibrationRejectedTls=TLS_OUT_OF_INDEXES; // Rejected Stop and its immediate Query share a native caller thread.
static unsigned calibrationNumber;
struct CalWriter {
    HANDLE handle=INVALID_HANDLE_VALUE;
    PathAlias* path=nullptr;
    GXCal::Config snapshot={};
    char* configText=nullptr; DWORD configLength=0;
    unsigned sent=0;
};
static CalWriter* calibrationWriter;
struct PendingCalWrite {
    OVERLAPPED overlapped; BYTE packet[65]; PendingCalWrite* next;
};
static PendingCalWrite* quarantinedWrites;
static unsigned quarantineCount;
static HWND calOwner() {
    HWND window=GetForegroundWindow(); DWORD process=0;
    if (window) GetWindowThreadProcessId(window,&process);
    return process==GetCurrentProcessId()?window:nullptr;
}
static int calMessage(const wchar_t* text,UINT flags) {
    return MessageBoxW(calOwner(),text,L"GX100 校准",flags|MB_SETFOREGROUND|MB_TASKMODAL);
}
struct CalGuardDiagnostics {
    bool processScan=false; DWORD vendorPid=0,processError=0; const char* processStage="not-run";
    unsigned rawStates=0,validRawStates=0; ULONGLONG rawAge=~0ULL;
    unsigned interfaces=0,gx=0,legacy=0; bool enumComplete=false,aliasMatched=false;
    DWORD enumError=0; const char* enumStage="not-run";
};
static bool vendorAppAbsent(CalGuardDiagnostics* diagnostic=nullptr) {
    HANDLE snapshot=CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS,0);
    if (snapshot==INVALID_HANDLE_VALUE) {
        if (diagnostic) { diagnostic->processError=GetLastError(); diagnostic->processStage="snapshot"; }
        return false;
    }
    PROCESSENTRY32W item={}; item.dwSize=sizeof(item); bool absent=true;
    if (!Process32FirstW(snapshot,&item)) {
        absent=false;
        if (diagnostic) { diagnostic->processError=GetLastError(); diagnostic->processStage="first"; }
    } else {
        do {
            if (wideEqual(item.szExeFile,L"GX100.exe")) {
                absent=false;
                if (diagnostic) { diagnostic->processScan=true; diagnostic->vendorPid=item.th32ProcessID; diagnostic->processStage="vendor-running"; }
                break;
            }
        } while (Process32NextW(snapshot,&item));
        if (absent) {
            DWORD error=GetLastError();
            if (diagnostic) { diagnostic->processError=error==ERROR_NO_MORE_FILES?0:error;
                diagnostic->processScan=error==ERROR_NO_MORE_FILES; diagnostic->processStage=error==ERROR_NO_MORE_FILES?"complete":"next"; }
            if (error!=ERROR_NO_MORE_FILES) absent=false;
        }
    }
    rawClose(snapshot); return absent;
}
static bool readCalibrationConfig(GXCal::Config& config,char*& text,DWORD& length) {
    text=nullptr; length=0;
    HANDLE f=rawCreate(calibrationConfigPath,GENERIC_READ,FILE_SHARE_READ,nullptr,OPEN_EXISTING,0,nullptr);
    if (f==INVALID_HANDLE_VALUE) return false;
    LARGE_INTEGER size;
    bool ok=GetFileSizeEx(f,&size) && size.QuadPart>0 && size.QuadPart<=65536;
    if (ok) {
        length=(DWORD)size.QuadPart;
        text=(char*)HeapAlloc(GetProcessHeap(),0,length);
        DWORD got=0;
        ok=text && rawRead(f,text,length,&got,nullptr) && got==length && GXCal::parseConfig(text,length,&config);
    }
    rawClose(f);
    if (!ok) { if (text) HeapFree(GetProcessHeap(),0,text); text=nullptr; length=0; }
    return ok;
}
static bool configStillMatches(const CalWriter& writer) {
    GXCal::Config current; char* text=nullptr; DWORD length=0;
    bool same=readCalibrationConfig(current,text,length) && length==writer.configLength &&
              !memcmp(text,writer.configText,length) && GXCal::sameConfig(current,writer.snapshot);
    if (text) HeapFree(GetProcessHeap(),0,text);
    return same;
}
static void disposeWriter(CalWriter* writer) {
    if (!writer) return;
    if (writer->handle!=INVALID_HANDLE_VALUE) rawClose(writer->handle);
    if (writer->configText) HeapFree(GetProcessHeap(),0,writer->configText);
    HeapFree(GetProcessHeap(),0,writer);
}
static bool freshRaw(BYTE output[17],CalGuardDiagnostics* diagnostic=nullptr) {
    bool found=false; ULONGLONG newest=0;
    AcquireSRWLockShared(&stateLock);
    // Sample after the lock: a completing read may have advanced rawTick while we waited.
    ULONGLONG now=GetTickCount64();
    for (DeviceState* p=devices;p;p=p->next) {
        if (diagnostic) { ++diagnostic->rawStates; if (p->rawFormatValid) ++diagnostic->validRawStates; }
        if (p->rawFormatValid && p->rawTick && p->rawTick>=newest) {
            newest=p->rawTick;
            if (now-p->rawTick<=2000) { memcpy(output,p->raw,17); found=true; }
        }
    }
    ReleaseSRWLockShared(&stateLock);
    if (diagnostic && newest) diagnostic->rawAge=now-newest;
    return found;
}
static bool uniquePhysicalGX(PathAlias*& selected,unsigned* gxCount=nullptr,bool* scanComplete=nullptr,
                             CalGuardDiagnostics* diagnostic=nullptr) {
    selected=nullptr; if (gxCount) *gxCount=0; if (scanComplete) *scanComplete=false;
    auto failure=[diagnostic](const char* stage,DWORD error) {
        if (diagnostic) { diagnostic->enumStage=stage; diagnostic->enumError=error; }
    };
    using ClassFn=HDEVINFO(WINAPI*)(const GUID*,PCWSTR,HWND,DWORD);
    using EnumFn=BOOL(WINAPI*)(HDEVINFO,PSP_DEVINFO_DATA,const GUID*,DWORD,PSP_DEVICE_INTERFACE_DATA);
    using DestroyFn=BOOL(WINAPI*)(HDEVINFO);
    HMODULE module=GetModuleHandleW(L"setupapi.dll");
    if (!module) { failure("module",GetLastError()); return false; }
    auto get=(ClassFn)GetProcAddress(module,"SetupDiGetClassDevsW");
    auto enumerate=(EnumFn)GetProcAddress(module,"SetupDiEnumDeviceInterfaces");
    auto detail=(DetailFn)GetProcAddress(module,"SetupDiGetDeviceInterfaceDetailW");
    auto destroy=(DestroyFn)GetProcAddress(module,"SetupDiDestroyDeviceInfoList");
    if (!get || !enumerate || !detail || !destroy) { failure("exports",ERROR_PROC_NOT_FOUND); return false; }
    static const GUID guid={0x4d1e55b2,0xf16f,0x11cf,{0x88,0xcb,0x00,0x11,0x11,0x00,0x00,0x30}};
    HDEVINFO set=get(&guid,nullptr,nullptr,DIGCF_PRESENT|DIGCF_DEVICEINTERFACE);
    if (set==INVALID_HANDLE_VALUE) { failure("class-devs",GetLastError()); return false; }
    unsigned gx=0,legacy=0; bool ok=true;
    for (DWORD i=0;;i++) {
        SP_DEVICE_INTERFACE_DATA data={}; data.cbSize=sizeof(data);
        if (!enumerate(set,nullptr,&guid,i,&data)) {
            DWORD error=GetLastError();
            if (error!=ERROR_NO_MORE_ITEMS) { ok=false; failure("enum",error); }
            break;
        }
        if (diagnostic) ++diagnostic->interfaces;
        if (i>=1024) { ok=false; failure("limit",ERROR_MORE_DATA); break; }
        DWORD required=0; detail(set,&data,nullptr,0,&required,nullptr); DWORD sizeError=GetLastError();
        if (required<sizeof(SP_DEVICE_INTERFACE_DETAIL_DATA_W) || required>65536) {
            ok=false; failure("detail-size",sizeError); break;
        }
        auto* path=(SP_DEVICE_INTERFACE_DETAIL_DATA_W*)HeapAlloc(GetProcessHeap(),HEAP_ZERO_MEMORY,required);
        if (!path) { ok=false; failure("allocation",ERROR_NOT_ENOUGH_MEMORY); break; }
        path->cbSize=sizeof(*path);
        if (!detail(set,&data,path,required,&required,nullptr)) { ok=false; failure("detail",GetLastError()); }
        else if (widePrefix(path->DevicePath,LR"(\\?\hid#vid_0483&pid_0531)")) {
            ++legacy;
        } else if (widePrefix(path->DevicePath,LR"(\\?\hid#vid_04b0&pid_5750)")) {
            HANDLE handle=rawCreate(path->DevicePath,0,FILE_SHARE_READ|FILE_SHARE_WRITE,nullptr,OPEN_EXISTING,0,nullptr);
            if (handle==INVALID_HANDLE_VALUE) { ok=false; failure("gx-open",GetLastError()); }
            else if (!isTarget(handle)) { ok=false; failure("gx-attributes",GetLastError()); }
            if (handle!=INVALID_HANDLE_VALUE) rawClose(handle);
            ++gx;
            AcquireSRWLockShared(&aliasLock);
            for (PathAlias* p=aliases;p;p=p->next) if (wideEqual(p->real,path->DevicePath)) selected=p;
            ReleaseSRWLockShared(&aliasLock);
            if (!selected) { ok=false; failure("gx-alias",ERROR_NOT_FOUND); }
        }
        HeapFree(GetProcessHeap(),0,path);
        if (!ok) break;
    }
    destroy(set);
    if (gxCount) *gxCount=gx;
    if (scanComplete) *scanComplete=ok;
    if (diagnostic) {
        diagnostic->gx=gx; diagnostic->legacy=legacy; diagnostic->enumComplete=ok; diagnostic->aliasMatched=selected!=nullptr;
        if (ok) { diagnostic->enumStage="complete"; diagnostic->enumError=0; }
    }
    return ok && gx==1 && selected && legacy==0;
}
static bool calibrationGuard(PathAlias*& path,BYTE raw[17],const char* site) {
    CalGuardDiagnostics diagnostic;
    bool host=calibrationHostAuthorized,requested=calibrationEnabled,hooks=calibrationHooksReady,input=enabled();
    bool vendorAbsent=vendorAppAbsent(&diagnostic);
    bool fresh=freshRaw(raw,&diagnostic);
    bool unique=uniquePhysicalGX(path,nullptr,nullptr,&diagnostic);
    bool accepted=host && requested && hooks && input && vendorAbsent && fresh && unique;
    char line[512];
    _snprintf_s(line,sizeof(line),_TRUNCATE,
      "calibration guard site=%s pass=%u host=%u requested=%u hooks=%u bridge=%u vendorAbsent=%u vendorPID=%lu processScan=%u processStage=%s processError=%lu rawFresh=%u rawStates=%u rawValid=%u rawAgeMs=%llu",
      site,accepted,host,requested,hooks,input,vendorAbsent,diagnostic.vendorPid,diagnostic.processScan,
      diagnostic.processStage,diagnostic.processError,fresh,diagnostic.rawStates,diagnostic.validRawStates,diagnostic.rawAge);
    logLine(line);
    _snprintf_s(line,sizeof(line),_TRUNCATE,
      "calibration guard enum site=%s unique=%u complete=%u interfaces=%u physicalGX=%u physicalLegacyDS8=%u aliasMatched=%u stage=%s error=%lu; SetupAPI direct export bypasses main IAT",
      site,unique,diagnostic.enumComplete,diagnostic.interfaces,diagnostic.gx,diagnostic.legacy,diagnostic.aliasMatched,
      diagnostic.enumStage,diagnostic.enumError);
    logLine(line);
    return accepted;
}
static void cleanQuarantine() {
    PendingCalWrite** link=&quarantinedWrites;
    while (*link) {
        auto* p=*link;
        if (WaitForSingleObject(p->overlapped.hEvent,0)==WAIT_OBJECT_0) {
            *link=p->next; rawClose(p->overlapped.hEvent); HeapFree(GetProcessHeap(),0,p); --quarantineCount;
        } else link=&p->next;
    }
}
static bool physicalCalibrationSend(void* context,const uint8_t packet[65]) {
    auto* writer=(CalWriter*)context;
    if (!writer || !calibrationHostAuthorized || !GXCal::validPacket(packet,writer->snapshot)) return false;
    PathAlias* current=nullptr; BYTE raw[17];
    if (!calibrationGuard(current,raw,packet[1]==2?"send-apply":((packet[2]==1 || packet[2]==3)?"send-start":"send-stop")) || current!=writer->path || writer->handle==INVALID_HANDLE_VALUE ||
        !isTarget(writer->handle)) return false;
    bool stop=packet[1]==1 && (packet[2]==2 || packet[2]==4);
    // STOP may end an in-progress session after the cfg changed; APPLY never uses stale parameters.
    if (!stop && !configStillMatches(*writer)) return false;
    cleanQuarantine(); if (quarantineCount>=4) return false;
    auto* io=(PendingCalWrite*)HeapAlloc(GetProcessHeap(),HEAP_ZERO_MEMORY,sizeof(PendingCalWrite));
    if (!io) return false;
    memcpy(io->packet,packet,65); io->overlapped.hEvent=CreateEventW(nullptr,TRUE,FALSE,nullptr);
    if (!io->overlapped.hEvent) { HeapFree(GetProcessHeap(),0,io); return false; }
    DWORD bytes=0; BOOL ok=rawWrite(writer->handle,io->packet,65,&bytes,&io->overlapped); DWORD error=GetLastError();
    bool completed=ok!=FALSE;
    if (ok) {
        DWORD actual=0;
        if (rawResult(writer->handle,&io->overlapped,&actual,FALSE)) bytes=actual;
        else { ok=FALSE; error=GetLastError(); }
    }
    if (!ok && error==ERROR_IO_PENDING) {
        DWORD wait=WaitForSingleObject(io->overlapped.hEvent,1500);
        if (wait==WAIT_OBJECT_0) { ok=rawResult(writer->handle,&io->overlapped,&bytes,FALSE); error=GetLastError(); completed=true; }
        else {
            rawCancelEx(writer->handle,&io->overlapped);
            DWORD drained=WaitForSingleObject(io->overlapped.hEvent,1500);
            if (drained==WAIT_OBJECT_0) { rawResult(writer->handle,&io->overlapped,&bytes,FALSE); completed=true; }
            ok=FALSE; error=ERROR_TIMEOUT;
        }
    } else if (!ok) completed=true; // Failed submission has no outstanding I/O.
    if (!completed) {
        // Kernel may still hold OVERLAPPED/buffer/event: retain all three until signalled.
        rawClose(writer->handle); writer->handle=INVALID_HANDLE_VALUE;
        io->next=quarantinedWrites; quarantinedWrites=io; ++quarantineCount;
        logLine("calibration write timeout: cancellation not drained; heap I/O quarantined, no further packets");
    } else { rawClose(io->overlapped.hEvent); HeapFree(GetProcessHeap(),0,io); }
    bool sent=ok && bytes==65;
    if (sent) ++writer->sent;
    char message[220]; _snprintf_s(message,sizeof(message),_TRUNCATE,
      "calibration vendor write opcode=%u command=%u bytes=%lu complete=%u error=%lu; no hardware ACK",
      packet[1],packet[2],bytes,sent,sent?0:error); logLine(message);
    return sent;
}
static void observeCalibration(const BYTE* report) {
    AcquireSRWLockExclusive(&calibrationLock);
    GXCal::observe(calibrationSession,report);
    ReleaseSRWLockExclusive(&calibrationLock);
}
static void publishCalibration(void* conn,GXCal::Session session,CalWriter* writer) {
    AcquireSRWLockExclusive(&calibrationLock);
    // A user can keep moving while a short confirmation is open. Preserve that evidence.
    if (session.phase==GXCal::Phase::Active && calibrationSession.phase==GXCal::Phase::Active && calibrationSession.seeded) {
        for (unsigned i=0;i<6;i++) {
            if (!session.seeded || calibrationSession.low[i]<session.low[i]) session.low[i]=calibrationSession.low[i];
            if (!session.seeded || calibrationSession.high[i]>session.high[i]) session.high[i]=calibrationSession.high[i];
        }
        session.seeded=true; if (session.samples<calibrationSession.samples) session.samples=calibrationSession.samples;
    }
    calibrationSession=session; calibrationWriter=writer; calibrationConn=conn;
    calibrationClaimed=true; calibrationInFlight=false;
    ReleaseSRWLockExclusive(&calibrationLock);
}
static void failCalibration(void* conn,const wchar_t* message) {
    GXCal::Session failed; failed.phase=GXCal::Phase::Failed; failed.error=GXCal::Error::Transport; failed.queryReady=true;
    publishCalibration(conn,failed,nullptr);
    logLine("calibration rejected before start or ended in failure; no success acknowledgement implied");
    calMessage(message,MB_OK|MB_ICONWARNING);
}
static bool ownsCalibrationUuid(void* conn,uint64_t uuid) {
    if (uuid!=gxNativeUuid) return false;
    AcquireSRWLockShared(&calibrationLock);
    bool ours=calibrationClaimed && calibrationConn==conn &&
              (calibrationInFlight || calibrationSession.phase==GXCal::Phase::Active);
    ReleaseSRWLockShared(&calibrationLock);
    if (ours) return true;
    AcquireSRWLockShared(&aliasLock); bool associated=aliases!=nullptr; ReleaseSRWLockShared(&aliasLock);
    if (!associated) return false;
    PathAlias* online=nullptr; unsigned count=0; bool complete=false;
    uniquePhysicalGX(online,&count,&complete);
    // A historical alias does not claim a genuine DS8X after GX disconnects.
    // An incomplete physical scan remains ambiguous and therefore fails closed.
    if (!complete || count!=0) return true;
    AcquireSRWLockExclusive(&calibrationLock);
    bool nowActive=calibrationClaimed && calibrationConn==conn &&
                   (calibrationInFlight || calibrationSession.phase==GXCal::Phase::Active);
    if (!nowActive && calibrationConn==conn) calibrationClaimed=false;
    ReleaseSRWLockExclusive(&calibrationLock);
    return nowActive;
}
static void rejectOverlappingCalibration(void* conn) {
    TlsSetValue(calibrationRejectedTls,conn);
    logLine("native calibration request rejected while another operation/connection is active; Query returns completed failure");
}
static int32_t WINAPI BridgeCalibrationStart(void* conn,uint64_t uuid) {
    if (!ownsCalibrationUuid(conn,uuid)) { TlsSetValue(calibrationRejectedTls,nullptr); return originalCalStart(conn,uuid); }
    if (InterlockedCompareExchange(&calibrationBusy,1,0)) { rejectOverlappingCalibration(conn); return 0x13; }
    AcquireSRWLockExclusive(&calibrationLock);
    if (calibrationSession.phase==GXCal::Phase::Active) {
        bool same=calibrationConn==conn;
        if (same) { calibrationSession.queryReady=false; calibrationSession.querySuccess=false; TlsSetValue(calibrationRejectedTls,nullptr); }
        else TlsSetValue(calibrationRejectedTls,conn);
        ReleaseSRWLockExclusive(&calibrationLock); InterlockedExchange(&calibrationBusy,0); return same?0:0x13;
    }
    TlsSetValue(calibrationRejectedTls,nullptr);
    CalWriter* previous=calibrationWriter; calibrationWriter=nullptr;
    calibrationSession=GXCal::Session{}; calibrationConn=conn; calibrationClaimed=true; calibrationInFlight=true;
    ++calibrationNumber;
    ReleaseSRWLockExclusive(&calibrationLock); disposeWriter(previous); cleanQuarantine();
    PathAlias* path=nullptr; BYTE raw[17];
    if (!calibrationGuard(path,raw,"start") || quarantineCount>=4) {
        failCalibration(conn,L"校准未开始：请仅连接一台GX100，关闭原厂软件，并确认设备正在更新输入。");
        InterlockedExchange(&calibrationBusy,0); return 0x13;
    }
    auto* writer=(CalWriter*)HeapAlloc(GetProcessHeap(),HEAP_ZERO_MEMORY,sizeof(CalWriter));
    if (!writer) { failCalibration(conn,L"校准未开始：无法分配事务内存。"); InterlockedExchange(&calibrationBusy,0); return 0x13; }
    new (writer) CalWriter{};
    writer->path=path;
    if (!readCalibrationConfig(writer->snapshot,writer->configText,writer->configLength)) {
        disposeWriter(writer); failCalibration(conn,L"校准未开始：无法读取原厂配置文件。不会使用猜测参数或修改配置。");
        InterlockedExchange(&calibrationBusy,0); return 0x13;
    }
    GXCal::Session session;
    writer->handle=rawCreate(path->real,GENERIC_WRITE,FILE_SHARE_READ|FILE_SHARE_WRITE,nullptr,OPEN_EXISTING,FILE_FLAG_OVERLAPPED,nullptr);
    if (writer->handle==INVALID_HANDLE_VALUE || !isTarget(writer->handle)) {
        disposeWriter(writer); failCalibration(conn,L"校准未开始：无法独立打开并确认真实GX100写句柄。");
        InterlockedExchange(&calibrationBusy,0); return 0x13;
    }
    // The original SimPro H calibration page owns the start/finish interaction.
    // GX SQ calibration remains a separate operation in its original vendor utility.
    bool started=GXCal::start(session,0,writer->snapshot,{physicalCalibrationSend,writer});
    if (started && !originalFlagStart(conn,uuid)) {
        session.phase=GXCal::Phase::Failed; session.error=GXCal::Error::Transport; session.queryReady=true; session.querySuccess=false; started=false;
        logLine("vendor calibration started but native memory start helper failed; state uncertain, no automatic follow-up writes");
    }
    if (started) {
        if (freshRaw(raw)) GXCal::observe(session,raw);
        char line[120]; _snprintf_s(line,sizeof(line),_TRUNCATE,"calibration #%u started mode=%s; cfg snapshotted; no automatic success claim",calibrationNumber,session.mode?"SQ":"H"); logLine(line);
        publishCalibration(conn,session,writer);
    } else {
        originalFlagStop(conn,uuid); disposeWriter(writer); publishCalibration(conn,session,nullptr);
        calMessage(L"本次校准未能正常开始。已停止后续操作；设备状态需重新验证或重新校准。",MB_OK|MB_ICONWARNING);
    }
    InterlockedExchange(&calibrationBusy,0); return started?0:0x13;
}
static int32_t WINAPI BridgeCalibrationStop(void* conn,uint64_t uuid) {
    if (!ownsCalibrationUuid(conn,uuid)) { TlsSetValue(calibrationRejectedTls,nullptr); return originalCalStop(conn,uuid); }
    if (InterlockedCompareExchange(&calibrationBusy,1,0)) { rejectOverlappingCalibration(conn); return 0x13; }
    AcquireSRWLockExclusive(&calibrationLock);
    GXCal::Session session=calibrationSession; CalWriter* writer=calibrationWriter;
    bool ours=calibrationClaimed && calibrationConn==conn;
    if (ours) { calibrationInFlight=true; TlsSetValue(calibrationRejectedTls,nullptr); }
    else TlsSetValue(calibrationRejectedTls,conn);
    ReleaseSRWLockExclusive(&calibrationLock);
    if (!ours) {
        calMessage(L"没有关联到本次GX100校准，未发送结束或保存命令。已有事务保持不变。",MB_OK|MB_ICONWARNING);
        InterlockedExchange(&calibrationBusy,0); return 0x13;
    }
    if (session.phase==GXCal::Phase::Idle) {
        disposeWriter(writer); failCalibration(conn,L"没有可确认的GX100活动校准，未发送结束或保存命令。");
        InterlockedExchange(&calibrationBusy,0); return 0x13;
    }
    if (session.phase==GXCal::Phase::Complete || session.phase==GXCal::Phase::Failed) {
        publishCalibration(conn,session,writer); InterlockedExchange(&calibrationBusy,0); return session.querySuccess?0:0x13;
    }
    PathAlias* path=nullptr; BYTE raw[17];
    if (!writer || !calibrationGuard(path,raw,"finish") || path!=writer->path) {
        originalFlagStop(conn,uuid); disposeWriter(writer);
        failCalibration(conn,L"设备断开、绑定不确定或原厂软件正在运行；未发送后续命令。不能保证恢复旧校准，请重新验证。");
        InterlockedExchange(&calibrationBusy,0); return 0x13;
    }
    bool motion=GXCal::hasMotion(session);
    GXCal::Config current; char* text=nullptr; DWORD length=0;
    bool configValid=readCalibrationConfig(current,text,length);
    bool exact=configValid && length==writer->configLength && !memcmp(text,writer->configText,length);
    if (text) HeapFree(GetProcessHeap(),0,text);
    // Clicking Finish on the original page supplies the user's confirmation.
    bool finished=GXCal::finish(session,true,configValid&&exact,current,{physicalCalibrationSend,writer});
    if (session.phase!=GXCal::Phase::Active) { originalFlagStop(conn,uuid); disposeWriter(writer); writer=nullptr; }
    publishCalibration(conn,session,writer);
    char line[180]; _snprintf_s(line,sizeof(line),_TRUNCATE,"calibration #%u finish result=%u phase=%u reason=%s; hardware ACK unavailable",
      calibrationNumber,finished,(unsigned)session.phase,GXCal::errorName(session.error)); logLine(line);
    if (!finished && !motion) calMessage(L"尚未检测到有效拨动。本次尚未结束/保存。请依次挂1至6挡，每挡保持约1秒，回空挡后再次点击完成。",MB_OK|MB_ICONWARNING);
    else if (session.phase==GXCal::Phase::Failed) calMessage(L"结束/保存未全部完成，或cfg.ini已变化。已停止后续写入，不自动重试，也不保证恢复旧校准。请重新验证或重新校准。",MB_OK|MB_ICONWARNING);
    InterlockedExchange(&calibrationBusy,0); return finished?0:0x13;
}
static bool WINAPI BridgeCalibrationQuery(void* conn,uint64_t uuid,bool* stateA,bool* done,bool* success) {
    bool original=originalCalQuery(conn,uuid,stateA,done,success);
    if (uuid!=gxNativeUuid || !done || !success) return original;
    bool rejected=TlsGetValue(calibrationRejectedTls)==conn;
    AcquireSRWLockExclusive(&calibrationLock);
    bool ours=calibrationClaimed && calibrationConn==conn;
    if (rejected || ours) GXCal::queryReply(calibrationSession,calibrationInFlight,rejected,*done,*success);
    ReleaseSRWLockExclusive(&calibrationLock);
    if (rejected) TlsSetValue(calibrationRejectedTls,nullptr); // The rejected Stop caller has received its terminal reply.
    return (ours || rejected)?true:original;
}
static bool installCalibrationHooks() {
    BYTE* base=(BYTE*)GetModuleHandleW(nullptr);
    void** start=(void**)(base+0x135c5c0),**stop=(void**)(base+0x135c5c8),**query=(void**)(base+0x135c7f8);
    void** flagStart=(void**)(base+0x135c7d0),**flagStop=(void**)(base+0x135c7d8);
    if (*start!=base+0x39a450 || *stop!=base+0x39aa20 || *query!=base+0x3a6210 ||
        *flagStart!=base+0x39da50 || *flagStop!=base+0x39dbf0) {
        logLine("calibration disabled: one of five exact native vtable pointers mismatched"); return false;
    }
    calibrationRejectedTls=TlsAlloc();
    if (calibrationRejectedTls==TLS_OUT_OF_INDEXES) {
        logLine("calibration disabled: cannot allocate request-local query state"); return false;
    }
    originalCalStart=(CalControlFn)*start; originalCalStop=(CalControlFn)*stop; originalCalQuery=(CalQueryFn)*query;
    originalFlagStart=(CalFlagFn)*flagStart; originalFlagStop=(CalFlagFn)*flagStop;
    DWORD protection; SIZE_T span=(BYTE*)(query+1)-(BYTE*)start;
    if (!VirtualProtect(start,span,PAGE_READWRITE,&protection)) {
        TlsFree(calibrationRejectedTls); calibrationRejectedTls=TLS_OUT_OF_INDEXES; return false;
    }
    InterlockedExchangePointer(start,(void*)BridgeCalibrationStart);
    InterlockedExchangePointer(stop,(void*)BridgeCalibrationStop);
    InterlockedExchangePointer(query,(void*)BridgeCalibrationQuery);
    DWORD ignored; VirtualProtect(start,span,protection,&ignored);
    calibrationHooksReady=true;
    logLine("calibration native H-only Start/Stop/Query installed; five pointers verified; original page Start/Finish; GX gears 1..6, not DS8 R/2/7/8; physical writes gated by authenticated SimPro, cfg, unique GX and fresh input");
    return true;
}
