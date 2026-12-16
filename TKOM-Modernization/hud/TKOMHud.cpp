#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <psapi.h>
#include <tlhelp32.h>
#include <string>
#include <sstream>
#include <iomanip>
#include <cstring>
#include <cwctype>
#include <cwchar>
#include <cerrno>
#include "OpaqueGatherTelemetry.h"

static DWORD g_pid=0; static HANDLE g_process=nullptr; static HWND g_game=nullptr;
static double g_cpu=0.0, g_fps=0.0; static SIZE_T g_memory=0; static bool g_frame_readable=false, g_fps_ready=false;
static ULONGLONG g_last_process=0,g_last_wall=0,g_last_tick=0; static DWORD g_last_frame=0;
static HANDLE g_telemetry_mapping=nullptr;
static const tkom::render::OpaqueGatherTelemetry* g_telemetry_view=nullptr;
static tkom::render::OpaqueGatherTelemetry g_telemetry{};
static bool g_telemetry_ready=false;

static ULONGLONG Ft(const FILETIME& f){ULARGE_INTEGER u{};u.LowPart=f.dwLowDateTime;u.HighPart=f.dwHighDateTime;return u.QuadPart;}
static bool Read32(uintptr_t a,DWORD& v){SIZE_T n=0;return g_process&&ReadProcessMemory(g_process,(void*)a,&v,4,&n)&&n==4;}

static DWORD FindPid(){HANDLE s=CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS,0);if(s==INVALID_HANDLE_VALUE)return 0;PROCESSENTRY32W e{sizeof(e)};DWORD p=0;if(Process32FirstW(s,&e))do{if(!_wcsicmp(e.szExeFile,L"TKOM.exe")){p=e.th32ProcessID;break;}}while(Process32NextW(s,&e));CloseHandle(s);return p;}
struct WindowSearch{DWORD pid;HWND hwnd;};
static BOOL CALLBACK FindWindowCallback(HWND w,LPARAM l){auto* x=(WindowSearch*)l;DWORD p=0;GetWindowThreadProcessId(w,&p);if(p==x->pid&&IsWindowVisible(w)&&!GetWindow(w,GW_OWNER)){x->hwnd=w;return FALSE;}return TRUE;}
static HWND FindGameWindow(){WindowSearch x{g_pid,nullptr};EnumWindows(FindWindowCallback,(LPARAM)&x);return x.hwnd;}

static void ReadOpaqueTelemetry(){if(!g_telemetry_mapping){wchar_t name[96]{};if(swprintf_s(name,L"Local\\TKOM-Rebirth-OpaqueGather-%lu",g_pid)<0)return;g_telemetry_mapping=OpenFileMappingW(FILE_MAP_READ,FALSE,name);if(g_telemetry_mapping)g_telemetry_view=(const tkom::render::OpaqueGatherTelemetry*)MapViewOfFile(g_telemetry_mapping,FILE_MAP_READ,0,0,sizeof(tkom::render::OpaqueGatherTelemetry));if(g_telemetry_mapping&&!g_telemetry_view){CloseHandle(g_telemetry_mapping);g_telemetry_mapping=nullptr;}}if(!g_telemetry_view){g_telemetry_ready=false;return;}for(int attempt=0;attempt<4;++attempt){LONG before=*reinterpret_cast<const volatile LONG*>(&g_telemetry_view->sequence);MemoryBarrier();if(before&1)continue;tkom::render::OpaqueGatherTelemetry copy{};std::memcpy(&copy,g_telemetry_view,sizeof(copy));MemoryBarrier();LONG after=*reinterpret_cast<const volatile LONG*>(&g_telemetry_view->sequence);if(before==after&&!(after&1)&&copy.magic==tkom::render::kOpaqueGatherTelemetryMagic&&copy.version==tkom::render::kOpaqueGatherTelemetryVersion&&copy.struct_size==sizeof(copy)){g_telemetry=copy;g_telemetry_ready=true;return;}}g_telemetry_ready=false;}
static void Follow(HWND hud){if(!g_game||!IsWindow(g_game))g_game=FindGameWindow();if(!g_game)return;if(GetForegroundWindow()!=g_game){ShowWindow(hud,SW_HIDE);return;}RECT r{};if(!GetWindowRect(g_game,&r))return;const int w=560,h=334,m=18;int x=r.right-w-m,y=r.top+m;MONITORINFO monitor{sizeof(monitor)};HMONITOR handle=MonitorFromWindow(g_game,MONITOR_DEFAULTTONEAREST);if(GetMonitorInfoW(handle,&monitor)){if(x+w>monitor.rcWork.right)x=monitor.rcWork.right-w;if(x<monitor.rcWork.left)x=monitor.rcWork.left;if(y+h>monitor.rcWork.bottom)y=monitor.rcWork.bottom-h;if(y<monitor.rcWork.top)y=monitor.rcWork.top;}SetWindowPos(hud,HWND_TOP,x,y,w,h,SWP_NOACTIVATE|SWP_SHOWWINDOW);}

static bool ReadEngineFrame(const HMODULE* modules, size_t count, DWORD& frame) {
    static HMODULE engine = nullptr;
    if (!engine) {
        for (size_t i=0; i<count; ++i) {
            wchar_t name[MAX_PATH]{};
            if (GetModuleBaseNameW(g_process, modules[i], name, MAX_PATH) &&
                _wcsicmp(name,L"Enforce3_ltcg.dll")==0) {
                engine=modules[i];
                break;
            }
        }
    }
    return engine && Read32(reinterpret_cast<uintptr_t>(engine)+0x4EE7E4,frame);
}
static void Sample(){if(!g_process)return;FILETIME c,e,k,u;if(GetProcessTimes(g_process,&c,&e,&k,&u)){ULONGLONG p=Ft(k)+Ft(u);FILETIME nfile{};GetSystemTimeAsFileTime(&nfile);ULONGLONG n=Ft(nfile);if(g_last_wall&&n>g_last_wall)g_cpu=(double)(p-g_last_process)/(double)(n-g_last_wall)*100.0;g_last_process=p;g_last_wall=n;}PROCESS_MEMORY_COUNTERS_EX m{};m.cb=sizeof(m);if(GetProcessMemoryInfo(g_process,(PROCESS_MEMORY_COUNTERS*)&m,sizeof(m)))g_memory=m.WorkingSetSize;g_frame_readable=false;HMODULE mods[1024]{};DWORD cb=0;if(EnumProcessModules(g_process,mods,sizeof(mods),&cb)&&cb<=sizeof(mods)){DWORD frame=0;if(ReadEngineFrame(mods,cb/sizeof(HMODULE),frame)){DWORD count=0;if(frame&&Read32(frame+0x28,count)){ULONGLONG t=GetTickCount64();if(g_last_tick&&t>g_last_tick){g_fps=(double)(count-g_last_frame)*1000.0/(double)(t-g_last_tick);g_fps_ready=true;}g_last_frame=count;g_last_tick=t;g_frame_readable=true;}}}ReadOpaqueTelemetry();}

static void Text(HDC dc,const wchar_t* s,int x,int y,COLORREF color,HFONT font){HFONT old=(HFONT)SelectObject(dc,font);SetBkMode(dc,TRANSPARENT);SetTextColor(dc,color);TextOutW(dc,x,y,s,(int)wcslen(s));SelectObject(dc,old);}
static LRESULT CALLBACK Wnd(HWND h,UINT m,WPARAM w,LPARAM l){
 if(m==WM_TIMER){if(WaitForSingleObject(g_process,0)!=WAIT_TIMEOUT){PostQuitMessage(0);return 0;}Sample();Follow(h);InvalidateRect(h,nullptr,FALSE);return 0;}
 if(m==WM_ERASEBKGND)return 1;
 if(m==WM_PAINT){
  PAINTSTRUCT p{};HDC dc=BeginPaint(h,&p);RECT r{};GetClientRect(h,&r);
  HBRUSH b=CreateSolidBrush(RGB(12,17,24));FillRect(dc,&r,b);DeleteObject(b);
  HPEN pen=CreatePen(PS_SOLID,1,RGB(64,87,105));HGDIOBJ op=SelectObject(dc,pen),ob=SelectObject(dc,GetStockObject(HOLLOW_BRUSH));
  Rectangle(dc,0,0,r.right-1,r.bottom-1);SelectObject(dc,ob);SelectObject(dc,op);DeleteObject(pen);
  HFONT title=CreateFontW(18,0,0,0,FW_BOLD,0,0,0,DEFAULT_CHARSET,0,0,CLEARTYPE_QUALITY,FF_DONTCARE,L"Segoe UI");
  HFONT body=CreateFontW(14,0,0,0,FW_NORMAL,0,0,0,DEFAULT_CHARSET,0,0,CLEARTYPE_QUALITY,FF_DONTCARE,L"Segoe UI");
  Text(dc,L"REBIRTH",16,8,RGB(117,220,255),title);
  std::wstringstream fps;fps<<L"FPS "<<(g_fps_ready?(std::wstringstream()<<std::fixed<<std::setprecision(1)<<g_fps).str():L"--")<<L"    CPU "<<std::fixed<<std::setprecision(1)<<g_cpu<<L"%";
  Text(dc,fps.str().c_str(),16,34,RGB(232,240,245),body);
  std::wstringstream ram;ram<<L"RAM "<<(g_memory/(1024*1024))<<L" MB    STATUS ONLINE";
  Text(dc,ram.str().c_str(),16,56,RGB(159,181,194),body);
  if(g_telemetry_ready){
   Text(dc,g_telemetry.enabled?L"OPAQUE GATHER: DIAGNOSTIC (NO REORDER)":L"OPAQUE GATHER: OFF",16,82,g_telemetry.enabled?RGB(117,220,255):RGB(159,181,194),body);
   std::wstringstream batches;batches<<L"Batches "<<g_telemetry.original_batches<<L" -> "<<g_telemetry.gathered_batches<<L"    Instances reordered "<<g_telemetry.instances_moved;
   Text(dc,batches.str().c_str(),16,104,RGB(232,240,245),body);
   std::wstringstream draws;draws<<L"Estimated draws avoided "<<g_telemetry.draws_avoided<<L"    Gather elapsed "<<(g_telemetry.gather_cpu_us/1000)<<L" ms";
   Text(dc,draws.str().c_str(),16,126,RGB(232,240,245),body);
   std::wstringstream workers;workers<<L"Worker tasks "<<g_telemetry.worker_tasks<<L"    Records "<<g_telemetry.worker_records<<L"    Candidates "<<g_telemetry.parallel_candidate_lists;
   Text(dc,workers.str().c_str(),16,148,RGB(232,240,245),body);
   std::wstringstream handoff;handoff<<L"Renderer consumed "<<g_telemetry.render_consumed_records<<L"    Worker-prepared "<<g_telemetry.worker_prepared_consumed;
   Text(dc,handoff.str().c_str(),16,170,RGB(159,181,194),body);
   std::wstringstream rejected;rejected<<L"State samples "<<g_telemetry.device_state_samples<<L" rejected "<<g_telemetry.reject_device_state<<L"  Input "<<g_telemetry.reject_input<<L" context "<<g_telemetry.reject_context<<L" worker "<<g_telemetry.reject_adaptive;
   Text(dc,rejected.str().c_str(),16,192,RGB(255,204,120),body);
   std::wstringstream states;states<<L"D3D blend "<<(g_telemetry.device_state_valid?g_telemetry.blend_enabled:9)<<L"  Z "<<(g_telemetry.device_state_valid?g_telemetry.z_enabled:9)<<L"  Z-write "<<(g_telemetry.device_state_valid?g_telemetry.z_write_enabled:9)<<L"  stencil "<<(g_telemetry.device_state_valid?g_telemetry.stencil_enabled:9)<<L"  (9=unavailable)";
   Text(dc,states.str().c_str(),16,214,RGB(159,181,194),body);
   uint64_t blend=0,z=0,zwrite=0,stencil=0;for(unsigned i=1;i<16;++i){if(i&1)blend+=g_telemetry.reject_state_masks[i];if(i&2)z+=g_telemetry.reject_state_masks[i];if(i&4)zwrite+=g_telemetry.reject_state_masks[i];if(i&8)stencil+=g_telemetry.reject_state_masks[i];}
   std::wstringstream masks;masks<<L"Sampled: blend "<<blend<<L" Z-off "<<z<<L" Z-write-off "<<zwrite<<L" stencil "<<stencil<<L" unavailable "<<g_telemetry.reject_state_unavailable;
   Text(dc,masks.str().c_str(),16,236,RGB(255,204,120),body);
   std::wstringstream cache;cache<<L"Cache hits: order "<<g_telemetry.cache_no_reorder_hits<<L" no-gain "<<g_telemetry.cache_no_savings_hits<<L" reordered "<<g_telemetry.cache_reordered_hits;
   Text(dc,cache.str().c_str(),16,258,RGB(159,181,194),body);
   std::wstringstream eligibility;eligibility<<L"Material: unreadable "<<g_telemetry.reject_material_unreadable<<L" non-instanced "<<g_telemetry.reject_material_noninstanced<<L" unsupported "<<g_telemetry.reject_material_unverified;
   Text(dc,eligibility.str().c_str(),16,280,RGB(255,204,120),body);
   std::wstringstream contract;contract<<L"Unproven order contract "<<g_telemetry.reject_order_contract<<L"  Sort wait rejected "<<g_telemetry.reject_sort_wait;
   Text(dc,contract.str().c_str(),16,302,RGB(255,204,120),body);
  }else{
   Text(dc,L"OPAQUE GATHER: no runtime telemetry",16,82,RGB(159,181,194),body);
   Text(dc,L"Enable the experimental module to view gather counters",16,104,RGB(159,181,194),body);
  }
  DeleteObject(title);DeleteObject(body);EndPaint(h,&p);return 0;
 }
 return DefWindowProcW(h,m,w,l);
}

int WINAPI wWinMain(HINSTANCE hi,HINSTANCE,LPWSTR args,int){while(*args&&iswspace(*args))++args;if(*args){if(*args<L'0'||*args>L'9')return 2;wchar_t* end=nullptr;errno=0;unsigned long pid=wcstoul(args,&end,10);while(*end&&iswspace(*end))++end;if(*end||pid==0||errno==ERANGE)return 2;g_pid=static_cast<DWORD>(pid);}else g_pid=FindPid();if(!g_pid)return 2;g_process=OpenProcess(PROCESS_QUERY_INFORMATION|PROCESS_VM_READ|SYNCHRONIZE,FALSE,g_pid);if(!g_process)return 3;g_game=FindGameWindow();WNDCLASSW c{};c.hInstance=hi;c.lpfnWndProc=Wnd;c.lpszClassName=L"TKOMRebirthHud";RegisterClassW(&c);HWND h=CreateWindowExW(WS_EX_LAYERED|WS_EX_TRANSPARENT|WS_EX_NOACTIVATE|WS_EX_TOOLWINDOW,c.lpszClassName,L"TKOM Rebirth HUD",WS_POPUP,0,0,560,334,g_game,nullptr,hi,nullptr);if(!h){CloseHandle(g_process);return 4;}SetLayeredWindowAttributes(h,0,236,LWA_ALPHA);Follow(h);SetTimer(h,1,500,nullptr);MSG m{};while(GetMessageW(&m,nullptr,0,0)>0){TranslateMessage(&m);DispatchMessageW(&m);}KillTimer(h,1);DestroyWindow(h);if(g_telemetry_view)UnmapViewOfFile((void*)g_telemetry_view);if(g_telemetry_mapping)CloseHandle(g_telemetry_mapping);CloseHandle(g_process);return 0;}
