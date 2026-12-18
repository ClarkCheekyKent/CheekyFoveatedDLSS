#pragma once
#include <windows.h>
#include <pdh.h>
#include <pdhmsg.h>
#include <tlhelp32.h>
#include <dxgi1_4.h>
#include <wrl/client.h>
#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cwchar>
#include <map>
#include <mutex>
#include <string>
#include <vector>
#pragma comment(lib, "pdh.lib")
#pragma comment(lib, "dxgi.lib")

namespace cheeky::foveated_dlss {
// Whole-system and game-process CPU/GPU load, sampled once per second on a
// background thread (PDH GPU engine enumeration can take several ms, so it
// never runs on the game's frame tick). An engine's busy time is the sum over
// processes. Rendering, frame generation and DLSS 5 run on separate engines at
// the same time, so the busiest one alone (Task Manager's figure) leaves out
// much of the work. NVIDIA's own counter gives the whole GPU; elsewhere it is
// estimated from the engines.
struct SystemLoadSample {
    bool valid{},gpu_valid{};
    std::uint64_t tick{},samples{};
    double cpu_total{},cpu_busiest_core{},cpu_process{}; // Percent; process is of all logical cores.
    double gpu_busy{},gpu_game{};                       // Percent of the game's adapter, and the game's share of it.
    // Percent by kind of engine, as Windows names them. There is no counter
    // for the tensor cores: their work shows up in the engine that runs it.
    double gpu_3d{},gpu_graphics{},gpu_compute{},gpu_flow{},gpu_copy{};
    double gpu_game_3d{},gpu_game_graphics{};           // The game's part of the first two.
    std::uint64_t vram_used{};                          // Bytes of the adapter's own memory, by every program; 0: unknown.
    std::uint64_t pi_server_vram{};                      // Dedicated bytes attributed to pi_server.exe on this adapter.
    bool pi_server_vram_valid{};
    double gpu_encode{};                                // Video encode engine (Virtual Desktop streaming).
    char gpu_engine[16]{};                              // Engine type of the busiest render/compute engine.
    double collect_ms{},collect_max_ms{};               // Last and worst PDH collection time.
};

// The share of time at least one engine works, if they overlap by chance.
inline double any_busy(const std::vector<double>& engines) noexcept {
    double idle=1;for(const auto percent:engines)idle*=1-std::clamp(percent,0.,100.)/100;
    return 100*(1-idle);
}

// How busy the PC's only NVIDIA GPU is, from the driver's nvml.dll.
class NvidiaLoad {
public:
    NvidiaLoad() noexcept {
        library=LoadLibraryExW(L"nvml.dll",nullptr,LOAD_LIBRARY_SEARCH_SYSTEM32);
        const auto init=find<int(*)()>("nvmlInit_v2");const auto count=find<int(*)(unsigned*)>("nvmlDeviceGetCount_v2");
        const auto first=find<int(*)(unsigned,void**)>("nvmlDeviceGetHandleByIndex_v2");
        rates=find<int(*)(void*,unsigned*)>("nvmlDeviceGetUtilizationRates");
        if(!init||!count||!first||!rates||init())return;
        started=true;unsigned devices{};
        if(count(&devices)||devices!=1||first(0,&device))device=nullptr;
    }
    ~NvidiaLoad(){if(started)if(const auto shutdown=find<int(*)()>("nvmlShutdown"))shutdown();if(library)FreeLibrary(library);}
    NvidiaLoad(const NvidiaLoad&)=delete;NvidiaLoad& operator=(const NvidiaLoad&)=delete;
    bool busy(double& percent) const noexcept {unsigned value[2]{};if(!device||rates(device,value))return false;percent=value[0];return true;} // GPU, memory.
private:
    template<class F> F find(const char* name) const noexcept {return library?reinterpret_cast<F>(GetProcAddress(library,name)):nullptr;}
    HMODULE library{};void* device{};int(*rates)(void*,unsigned*){};bool started{};
};
inline bool nvidia_adapter(LUID luid) noexcept {
    Microsoft::WRL::ComPtr<IDXGIFactory4> factory;Microsoft::WRL::ComPtr<IDXGIAdapter1> adapter;DXGI_ADAPTER_DESC1 desc{};
    return SUCCEEDED(CreateDXGIFactory1(IID_PPV_ARGS(&factory)))&&SUCCEEDED(factory->EnumAdapterByLuid(luid,IID_PPV_ARGS(&adapter)))&&
        SUCCEEDED(adapter->GetDesc1(&desc))&&desc.VendorId==0x10DE;
}

class SystemLoadSampler {
public:
    // Starts the sampler once; the thread keeps this module loaded while it runs.
    void ensure_started() noexcept {
        if(running.exchange(true)){stop_requested=false;return;}
        HMODULE self{};
        if(!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS,reinterpret_cast<LPCWSTR>(&thread_main),&self)){running=false;return;}
        stop_requested=false;
        if(auto thread=CreateThread(nullptr,0,&thread_main,this,0,nullptr))CloseHandle(thread);
        else {FreeLibrary(self);running=false;}
    }
    // The thread exits within a second and releases its module reference.
    void stop() noexcept {stop_requested=true;}
    void set_adapter(LUID value) noexcept {std::lock_guard lock(mutex);luid=value;}
    SystemLoadSample latest() const noexcept {std::lock_guard lock(mutex);return sample;}

private:
    mutable std::mutex mutex;
    SystemLoadSample sample;
    LUID luid{};
    std::atomic<bool> running{},stop_requested{};

    static DWORD WINAPI thread_main(void* context) {
        SetThreadDescription(GetCurrentThread(),L"Cheeky system load");
        static_cast<SystemLoadSampler*>(context)->run();
        HMODULE self{};
        GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS|GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
            reinterpret_cast<LPCWSTR>(&thread_main),&self);
        FreeLibraryAndExitThread(self,0);
    }
    static std::uint64_t file_time(const FILETIME& t) noexcept {return (std::uint64_t(t.dwHighDateTime)<<32)|t.dwLowDateTime;}
    static bool formatted(PDH_HCOUNTER counter,std::vector<unsigned char>& storage,PDH_FMT_COUNTERVALUE_ITEM_W*& items,DWORD& count,
                          DWORD format=PDH_FMT_DOUBLE|PDH_FMT_NOCAP100) {
        DWORD bytes{};count=0;
        if(PdhGetFormattedCounterArrayW(counter,format,&bytes,&count,nullptr)!=PDH_MORE_DATA)return false;
        storage.resize(bytes);items=reinterpret_cast<PDH_FMT_COUNTERVALUE_ITEM_W*>(storage.data());
        return PdhGetFormattedCounterArrayW(counter,format,&bytes,&count,items)==ERROR_SUCCESS;
    }
    static void sample_pi_server_memory(PDH_HCOUNTER counter,LUID adapter,std::vector<unsigned char>& storage,SystemLoadSample& sample) {
        const auto processes=CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS,0);
        if(processes==INVALID_HANDLE_VALUE)return;
        std::vector<DWORD> servers;
        PROCESSENTRY32W entry{sizeof(entry)};
        for(BOOL more=Process32FirstW(processes,&entry);more;more=Process32NextW(processes,&entry))
            if(_wcsicmp(entry.szExeFile,L"pi_server.exe")==0)servers.push_back(entry.th32ProcessID);
        CloseHandle(processes);
        if(servers.empty())return;

        PDH_FMT_COUNTERVALUE_ITEM_W* items{};DWORD count{};
        if(!formatted(counter,storage,items,count,PDH_FMT_LARGE))return;
        for(DWORD i=0;i<count;++i){
            const auto& value=items[i].FmtValue;
            if((value.CStatus!=PDH_CSTATUS_VALID_DATA&&value.CStatus!=PDH_CSTATUS_NEW_DATA)||value.largeValue<0)continue;
            unsigned long pid{},high{},low{};
            // Windows reports separate process entries for each adapter LUID and physical node.
            if(swscanf_s(items[i].szName,L"pid_%lu_luid_0x%8lx_0x%8lx",&pid,&high,&low)!=3||
               high!=static_cast<unsigned long>(adapter.HighPart)||low!=adapter.LowPart||
               std::find(servers.begin(),servers.end(),pid)==servers.end())continue;
            sample.pi_server_vram+=static_cast<std::uint64_t>(value.largeValue);
            sample.pi_server_vram_valid=true;
        }
    }
    void run() noexcept {
        PDH_HQUERY query{};PDH_HCOUNTER cores{},engines{},memory{},process_memory{};
        if(PdhOpenQueryW(nullptr,0,&query)==ERROR_SUCCESS){
            if(PdhAddEnglishCounterW(query,L"\\Processor(*)\\% Processor Time",0,&cores)!=ERROR_SUCCESS)cores=nullptr;
            if(PdhAddEnglishCounterW(query,L"\\GPU Engine(*)\\Utilization Percentage",0,&engines)!=ERROR_SUCCESS)engines=nullptr;
            if(PdhAddEnglishCounterW(query,L"\\GPU Adapter Memory(*)\\Dedicated Usage",0,&memory)!=ERROR_SUCCESS)memory=nullptr;
            if(PdhAddEnglishCounterW(query,L"\\GPU Process Memory(*)\\Dedicated Usage",0,&process_memory)!=ERROR_SUCCESS)process_memory=nullptr;
            PdhCollectQueryData(query);
        }
        FILETIME idle0{},kernel0{},user0{},created{},exited{},pkernel0{},puser0{};
        GetSystemTimes(&idle0,&kernel0,&user0);GetProcessTimes(GetCurrentProcess(),&created,&exited,&pkernel0,&puser0);
        wchar_t pid_tag[32]{};swprintf_s(pid_tag,L"pid_%lu_",GetCurrentProcessId());
        std::vector<unsigned char> storage;std::uint64_t samples{};
        const NvidiaLoad nvidia;LUID checked{};bool on_nvidia{};
        double collect_max{};
        const auto ms_since=[](LARGE_INTEGER start){LARGE_INTEGER now{},freq{};QueryPerformanceCounter(&now);QueryPerformanceFrequency(&freq);
            return 1000.*double(now.QuadPart-start.QuadPart)/double(freq.QuadPart);};
        while(!stop_requested){
            for(unsigned i=0;i<10&&!stop_requested;++i)Sleep(100);
            if(stop_requested)break;
            SystemLoadSample next;next.tick=GetTickCount64();next.samples=++samples;
            FILETIME idle{},kernel{},user{},pkernel{},puser{};
            if(GetSystemTimes(&idle,&kernel,&user)&&GetProcessTimes(GetCurrentProcess(),&created,&exited,&pkernel,&puser)){
                const auto busy_total=(file_time(kernel)-file_time(kernel0))+(file_time(user)-file_time(user0)); // Kernel time includes idle.
                const auto idle_delta=file_time(idle)-file_time(idle0);
                const auto process=(file_time(pkernel)-file_time(pkernel0))+(file_time(puser)-file_time(puser0));
                if(busy_total){
                    next.cpu_total=100.*double(busy_total-idle_delta)/double(busy_total);
                    // Wall time per core equals system time divided by logical cores.
                    next.cpu_process=100.*double(process)/double(busy_total);
                    next.valid=true;
                }
                idle0=idle;kernel0=kernel;user0=user;pkernel0=pkernel;puser0=puser;
            }
            LARGE_INTEGER collect_start{};QueryPerformanceCounter(&collect_start);
            const bool collected=query&&PdhCollectQueryData(query)==ERROR_SUCCESS;
            next.collect_ms=ms_since(collect_start);collect_max=(std::max)(collect_max,next.collect_ms);next.collect_max_ms=collect_max;
            if(collected){
                PDH_FMT_COUNTERVALUE_ITEM_W* items{};DWORD count{};
                if(cores&&formatted(cores,storage,items,count))
                    for(DWORD i=0;i<count;++i)if(items[i].FmtValue.CStatus==ERROR_SUCCESS&&!std::wcsstr(items[i].szName,L"_Total"))
                        next.cpu_busiest_core=(std::max)(next.cpu_busiest_core,items[i].FmtValue.doubleValue);
                LUID adapter{};{std::lock_guard lock(mutex);adapter=luid;}
                wchar_t luid_tag[64]{};
                if(adapter.LowPart||adapter.HighPart)swprintf_s(luid_tag,L"luid_0x%08lX_0x%08lX_",static_cast<unsigned long>(adapter.HighPart),adapter.LowPart);
                if(memory&&luid_tag[0]&&formatted(memory,storage,items,count))
                    for(DWORD i=0;i<count;++i)if(items[i].FmtValue.CStatus==ERROR_SUCCESS&&std::wcsstr(items[i].szName,luid_tag))
                        next.vram_used+=static_cast<std::uint64_t>(items[i].FmtValue.doubleValue);
                if(process_memory&&luid_tag[0])sample_pi_server_memory(process_memory,adapter,storage,next);
                if(engines&&formatted(engines,storage,items,count)){
                    // Engine key: everything after "luid_", e.g. luid_..._phys_0_eng_0_engtype_3D.
                    std::map<std::wstring,std::pair<double,double>> per_engine; // total, game
                    for(DWORD i=0;i<count;++i){
                        if(items[i].FmtValue.CStatus!=ERROR_SUCCESS)continue;
                        const std::wstring name=items[i].szName;
                        const auto at=name.find(L"luid_");if(at==std::wstring::npos)continue;
                        if(luid_tag[0]&&name.find(luid_tag)==std::wstring::npos)continue;
                        auto& e=per_engine[name.substr(at)];
                        e.first+=items[i].FmtValue.doubleValue;
                        if(name.find(pid_tag)==0)e.second+=items[i].FmtValue.doubleValue;
                    }
                    std::vector<double> rendering;double busiest{},game{},all{};
                    for(const auto& [engine,value]:per_engine){
                        const auto type=engine.find(L"engtype_");
                        const auto label=type==std::wstring::npos?std::wstring{}:engine.substr(type+8);
                        const auto is=[&](const wchar_t* kind){return label.rfind(kind,0)==0;};
                        if(is(L"VideoEncode")){next.gpu_encode=(std::max)(next.gpu_encode,value.first);continue;}
                        if(is(L"Copy")){next.gpu_copy=(std::max)(next.gpu_copy,value.first);continue;}
                        if(is(L"OFA")){next.gpu_flow=(std::max)(next.gpu_flow,value.first);continue;}
                        if(is(L"3D")){next.gpu_3d+=value.first;next.gpu_game_3d+=value.second;}
                        else if(is(L"Graphics")){next.gpu_graphics+=value.first;next.gpu_game_graphics+=value.second;}
                        else if(is(L"Compute")||is(L"Cuda"))next.gpu_compute+=value.first;
                        else continue; // Video decode and other fixed-function units.
                        rendering.push_back(value.first);all+=value.first;game+=value.second;
                        if(value.first>busiest){
                            busiest=value.first;
                            for(std::size_t k=0;k+1<sizeof(next.gpu_engine);++k)next.gpu_engine[k]=k>=label.size()?'\0':label[k]<128?char(label[k]):'?';
                        }
                    }
                    if(adapter.LowPart!=checked.LowPart||adapter.HighPart!=checked.HighPart){checked=adapter;on_nvidia=nvidia_adapter(adapter);}
                    if(!on_nvidia||!nvidia.busy(next.gpu_busy))next.gpu_busy=any_busy(rendering);
                    if(all>0)next.gpu_game=next.gpu_busy*(std::min)(game/all,1.);
                    for(auto* percent:{&next.gpu_busy,&next.gpu_encode,&next.gpu_copy,&next.gpu_flow,&next.gpu_3d,&next.gpu_graphics,&next.gpu_compute})
                        *percent=(std::min)(*percent,100.);
                    next.gpu_valid=!per_engine.empty();
                }
            }
            std::lock_guard lock(mutex);sample=next;
        }
        if(query)PdhCloseQuery(query);
        running=false;
    }
};
}
