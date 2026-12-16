#define TKOMCORE_BUILD
#include "BulletMaintenance.h"

#if defined(_M_IX86)
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <array>
#include <atomic>
#include <cstring>
#include <emmintrin.h>
#endif

namespace tkom::bullet {
#if defined(_M_IX86)
namespace {

constexpr int32_t kMinimumPasses = 32;
// Both trees are consumed by the collide phase immediately after maintenance.
// A worker hand-off is useful only when the two trees can run concurrently;
// submitting one tree and then waiting for it before doing the other is a
// strict loss (the owner thread has no independent work at this boundary).
// Keep small dynamic budgets on the original path and require a paired,
// sufficiently large maintenance batch before routing either tree.
constexpr int32_t kMinimumInlinePasses = 16;
constexpr uint32_t kExceptionFlags = 0x3f;
constexpr uint32_t kExceptionMasks = 0x1f80;
constexpr uint32_t kPairSlot = 0x3D69DC;
constexpr uint32_t kCalculatePairs = 0x32F730;
constexpr uint32_t kCollideRemainder = 0x32F1ED;
constexpr uint32_t kOptimizeTree = 0x34BF80;
constexpr uint32_t kProcessIslandSlot = 0x3D7154;
constexpr uint32_t kProcessIsland = 0x360C40;
constexpr uint32_t kIslandDispatch = 0x360D09;
const void* original_island = nullptr;
const void* dispatch_island = nullptr;
const uint8_t* sorted_constraints = nullptr;

using NativePairStep = void (__thiscall*)(void*, void*);
NativePairStep original_pairs = nullptr;
NativePairStep deferred_removal = nullptr;
OptimizeTree optimize_tree = nullptr;
const uint32_t* engine_cookie = nullptr;
const void* collide_remainder = nullptr;
std::atomic<uint32_t> calls{0};
std::atomic<uint32_t> delegated{0};
std::atomic<uint32_t> dynamic_inline{0};
enum class RejectReason : uint32_t {
    Budget = 0, DynamicPasses, FixedPasses, TreeGuard, LockBusy, SubmitFailed
};
std::array<std::atomic<uint32_t>, 6> rejected{};
SRWLOCK routing = SRWLOCK_INIT;
TKOM_Scheduler* physics_scheduler = nullptr;
TKOM_TaskGraph* maintenance_task = nullptr;
BorrowNativePool borrow_sort_pool = nullptr;
bool routing_enabled = false;

constexpr unsigned kIterations = 0x359B30, kIterationSlot = 0x3D6FC0;
using SolveRow = void (__stdcall*)(void*,void*,void*);
SolveRow solve_row = nullptr;
uint8_t *iteration_copy = nullptr, *serial_rows = nullptr, *after_rows = nullptr;
TKOM_TaskGraph* row_task = nullptr;
volatile LONG conflict=0;
std::atomic<uint32_t> solved_worker_batches{0};
struct alignas(16) Row {
    uint8_t prefix[128];
    void *a, *b;
    uint8_t suffix[56];
};
static_assert(sizeof(Row) == 192);
struct Range {
    Row* begin;
    Row* end;
    unsigned control;
    unsigned raised = 0;
};
void SolveRange(Row* first, Row* end) {
    for (; first != end; ++first) solve_row(first->a, first->b, first);
}
void __cdecl WorkerRows(void* arg) {
    auto& r = *static_cast<Range*>(arg);
    const unsigned saved = _mm_getcsr();
    _mm_setcsr(r.control);
    SolveRange(r.begin, r.end);
    r.raised = _mm_getcsr() & 63;
    _mm_setcsr(saved);
    solved_worker_batches.fetch_add(1,std::memory_order_relaxed);
}

// Each 0x35D2D0 call mutates its own impulse and the delta velocities
// at +1C0/+1D0 of BOTH endpoints. Even fixed bodies count as writers.
// Find a contiguous cut without changing Gauss-Seidel order in either half.
bool __fastcall ParallelRows(uint8_t* solver) {
    const unsigned count = *reinterpret_cast<unsigned*>(solver + 0x1c);
    const unsigned csr = _mm_getcsr();
    if (count < 2048 || count > 8192 || (csr & 0x1f80) != 0x1f80 ||
        !TryAcquireSRWLockExclusive(&routing)) return false;
    struct Release { ~Release() { ReleaseSRWLockExclusive(&routing); } } release;
    if (!routing_enabled) return false;
    Row* rows = *reinterpret_cast<Row**>(solver + 0x24);
    if (!rows || (reinterpret_cast<uintptr_t>(rows) & 15)) return false;
    // The routing lock owns this plan. Recheck every endpoint after native
    // callbacks, including negative plans. Never cache impulses or velocities.
    struct Ends { uintptr_t a,b; };
    static Ends endpoints[8192];
    static unsigned planned=0, mid=0;
    unsigned same=0;
    if (planned==count) {
        while (same<count && endpoints[same].a==reinterpret_cast<uintptr_t>(rows[same].a)
            && endpoints[same].b==reinterpret_cast<uintptr_t>(rows[same].b)) ++same;
    }
    if (same!=count) {
        planned=0;
        // Each endpoint forbids cuts from its first to its last occurrence.
        // A prefix maximum finds the most balanced legal cut in linear time.
        static unsigned last[32768], reach[8192];
        static uintptr_t keys[32768];
        std::memset(last,0,sizeof(last));
        for (unsigned i=count; i--;) {
            endpoints[i]={reinterpret_cast<uintptr_t>(rows[i].a),reinterpret_cast<uintptr_t>(rows[i].b)};
            reach[i]=i+1;
            for (auto v : {endpoints[i].a,endpoints[i].b}) {
                if (!v || (v&15)) return false;
                unsigned slot=((v>>4)*2654435761u)>>17;
                while (last[slot] && keys[slot]!=v) slot=(slot+1)&32767;
                keys[slot]=v;
                if (!last[slot]) last[slot]=i+1;
                if (last[slot]>reach[i]) reach[i]=last[slot];
            }
        }
        mid=0;
        unsigned end=0, best=0;
        for (unsigned cut=1;cut<count;++cut) {
            if (reach[cut-1]>end) end=reach[cut-1];
            const unsigned smaller=cut<count-cut ? cut : count-cut;
            if (end==cut && smaller>=count/3 && smaller>best) {
                mid=cut;
                best=smaller;
            }
        }
        if (!mid) InterlockedIncrement(&conflict);
        planned=count;
    }
    if (!mid) return false;
    Range range{rows,rows+mid,csr};
    struct Pair { Range* range; Row* end; } pair{&range,rows+count};
    const auto run = [](TKOM_Scheduler* s, void* data) {
        auto& work = *static_cast<Pair*>(data);
        const TKOM_TaskDesc task{WorkerRows,work.range,TKOM_PRIORITY_HIGH,0};
        if (!s || !TKOM_GetWorkerCount(s) ||
            TKOM_SubmitReusableTask(s,&task,&row_task) != TKOM_OK) return false;
        SolveRange(work.range->end,work.end);
        TKOM_WaitGraph(row_task,UINT32_MAX);
        _mm_setcsr(_mm_getcsr() | work.range->raised);
        return true;
    };
    const auto result = borrow_sort_pool ? borrow_sort_pool(run,&pair) : NativePoolResult::unavailable;
    if (result != NativePoolResult::unavailable) return result == NativePoolResult::eligible;
    if (!physics_scheduler) {
        TKOM_SchedulerConfig cfg{};
        cfg.struct_size = sizeof(cfg);
        cfg.worker_count = 1;
        if (TKOM_CreateSchedulerForFamily(&cfg,TKOM_WORKER_PHYSICS,&physics_scheduler) != TKOM_OK)
            return false;
    }
    return run(physics_scheduler,&pair);
}

// Solve complete connected components, including all iterations, without
// copying bodies. A friction command also depends on its normal impulse.
SolveRow solve_contact=nullptr;
std::atomic<unsigned> componentRuns{0}, callbackRefusals{0}, connectedRefusals{0};
uint8_t* finishSolve=nullptr;
struct Command { Row* row; Row* normal; SolveRow apply; };
struct Batch {
    Command cmds[1024];
    unsigned size,iterations,control,raised;
};
void ComputeSpan(const Command* commands,unsigned begin,unsigned end) {
        for(unsigned j=begin;j<end;++j) {
            const auto& c=commands[j];
            Row* r=c.row;
            if(c.normal) {
                float impulse,mu;
                std::memcpy(&impulse,c.normal->prefix+0x60,4);
                if(!_mm_comigt_ss(_mm_set_ss(impulse),_mm_setzero_ps())) continue;
                std::memcpy(&mu,r->prefix+0x70,4);
                const auto limit=_mm_mul_ss(_mm_set_ss(mu),_mm_set_ss(impulse));
                const float hi=_mm_cvtss_f32(limit);
                const float lo=_mm_cvtss_f32(_mm_xor_ps(limit,_mm_set_ss(-0.0f)));
                std::memcpy(r->suffix+12,&lo,4);
                std::memcpy(r->suffix+16,&hi,4);
            }
            c.apply(r->a,r->b,r);
        }
}
void ComputeBatch(Batch& b) {
    for(unsigned step=0;step<b.iterations;++step) ComputeSpan(b.cmds,0,b.size);
}
void __cdecl WorkerBatch(void* raw) {
    auto& batch=*static_cast<Batch*>(raw);
    const unsigned saved=_mm_getcsr();
    _mm_setcsr(batch.control);
    ComputeBatch(batch);
    batch.raised=_mm_getcsr()&63;
    _mm_setcsr(saved);
    solved_worker_batches.fetch_add(1,std::memory_order_relaxed);
    componentRuns.fetch_add(1,std::memory_order_relaxed);
}
// A release/acquire handoff for a single producer and a single consumer.
// Only park after a short spin. Recheck under the lock to avoid lost wakes.
struct alignas(64) Phase {
    std::atomic<unsigned> value{0};
    SRWLOCK lock=SRWLOCK_INIT;
    CONDITION_VARIABLE changed=CONDITION_VARIABLE_INIT;
    void Publish(unsigned step) {
        value.store(step,std::memory_order_release);
        AcquireSRWLockExclusive(&lock);
        WakeConditionVariable(&changed);
        ReleaseSRWLockExclusive(&lock);
    }
    void Await(unsigned step) {
        for(unsigned i=0;i<128;++i) {
            if(value.load(std::memory_order_acquire)>=step) return;
            YieldProcessor();
        }
        AcquireSRWLockExclusive(&lock);
        while(value.load(std::memory_order_acquire)<step)
            SleepConditionVariableSRW(&changed,&lock,INFINITE,0);
        ReleaseSRWLockExclusive(&lock);
    }
};
std::atomic<unsigned> chainRuns{0};
struct Chain {
    Phase ready,done;
    const Command* commands;
    unsigned width,total,steps,control,raised;
    static void __cdecl Prefix(void* raw) {
        auto& c=*static_cast<Chain*>(raw);
        const unsigned saved=_mm_getcsr();
        _mm_setcsr(c.control);
        for(unsigned i=1;i<c.steps;++i) {
            c.ready.Await(i);
            ComputeSpan(c.commands,0,c.width);
            c.done.Publish(i);
        }
        c.raised=_mm_getcsr()&63;
        _mm_setcsr(saved);
        solved_worker_batches.fetch_add(1,std::memory_order_relaxed);
        chainRuns.fetch_add(1,std::memory_order_relaxed);
    }
    bool Run(TKOM_Scheduler* pool) {
        if(!pool || !TKOM_GetWorkerCount(pool)) return false;
        ready.value.store(0); done.value.store(0);
        const TKOM_TaskDesc task{Prefix,this,TKOM_PRIORITY_HIGH,0};
        if(TKOM_SubmitReusableTask(pool,&task,&row_task)!=TKOM_OK) return false;
        // P M S | P M S becomes P M (S || P) M S. After admission the
        // native loop must never run, even when the worker starts late.
        ComputeSpan(commands,0,total-width);
        for(unsigned i=1;i<steps;++i) {
            ready.Publish(i);
            ComputeSpan(commands,total-width,total);
            done.Await(i);
            ComputeSpan(commands,width,total-width);
        }
        ComputeSpan(commands,total-width,total);
        TKOM_WaitGraph(row_task,UINT32_MAX);
        _mm_setcsr(_mm_getcsr()|raised);
        return true;
    }
};
struct ComponentPlan {
    Chain chain;
    unsigned width,rows;
    struct Writer { void* body; unsigned first,epoch,limit; };
    unsigned links[1024][4],degree[1024],suffixLimit[1024];
    unsigned epoch;
    Writer writers[4096];
    Command ordered[1024];
    unsigned parent[1024],weight[1024],lane[1024];
    Batch batches[2];
    unsigned Root(unsigned i) {
        while(parent[i]!=i) {parent[i]=parent[parent[i]]; i=parent[i];}
        return i;
    }
    bool Bind(unsigned i,void* body) {
        const auto address=reinterpret_cast<uintptr_t>(body);
        if(!address || (address&15)) return false;
        unsigned slot=((address>>4)*2654435761u)>>20;
        while(writers[slot].epoch==epoch && writers[slot].body!=body) slot=(slot+1)&4095;
        auto& w=writers[slot];
        links[i][degree[i]++]=slot;
        if(w.epoch!=epoch) w={body,i,epoch,i};
        else {
            parent[Root(i)]=Root(w.first);
            // Both the first and last occurrence must never be in the
            // overlapping windows. Include indirect normal-impulse reads.
            const unsigned tail=rows-1-i;
            const unsigned limit=w.first>tail ? w.first:tail;
            if(width>limit) width=limit;
        }
        return true;
    }
    // For each command find the largest prefix it can overlap. Propagate
    // limits backwards along all later consumers, so selecting a command
    // also selects every operation that must follow it on either endpoint.
    bool CollectSuffix(unsigned total) {
        unsigned histogram[1024]{};
        for(unsigned i=total;i--;) {
            unsigned bound=i;
            for(unsigned k=0;k<degree[i];++k) {
                const auto v=writers[links[i][k]].limit;
                if(v<bound) bound=v;
            }
            for(unsigned k=0;k<degree[i];++k) writers[links[i][k]].limit=bound;
            suffixLimit[i]=bound;
            ++histogram[bound];
        }
        unsigned eligible=0;
        for(unsigned p=total;p--;) {
            eligible+=histogram[p];
            if(p<128 || p*3<total) return false;
            if(eligible<p) continue;
            // The final p eligible commands are themselves closed under
            // successors. Stable partition preserves all per-body orders.
            unsigned middle=0,tail=total-p;
            for(unsigned i=0;i<total;++i) {
                const bool take=suffixLimit[i]>=p && eligible--<=p;
                batches[0].cmds[take?tail++:middle++]=ordered[i];
            }
            width=p;
            return true;
        }
        return false;
    }
    bool Build(unsigned* s,unsigned total,unsigned steps,unsigned control) {
        const unsigned joints=s[7], contacts=s[2];
        rows=total;
        width=total/2;
        chain.width=0;
        auto* general=reinterpret_cast<Row*>(s[9]);
        auto* normals=reinterpret_cast<Row*>(s[4]);
        auto* tangent=reinterpret_cast<Row*>(s[14]);
        auto* order=reinterpret_cast<unsigned*>(s[19]);
        auto* orderF=reinterpret_cast<unsigned*>(s[24]);
        if((joints&&!general)||(contacts&&(!normals||!order))||(s[12]&&(!tangent||!orderF)) ||
           ((s[9]|s[4]|s[14])&15)) return false;
        if(++epoch==0) {std::memset(writers,0,sizeof(writers)); ++epoch;}
        for(unsigned i=0;i<total;++i) {
            parent[i]=i; weight[i]=0; degree[i]=0;
            Command cmd{};
            if(i<joints) cmd={general+i,nullptr,solve_row};
            else if(i<joints+contacts) {
                const unsigned k=order[i-joints];
                if(k>=contacts) return false;
                cmd={normals+k,nullptr,solve_contact};
            } else {
                const unsigned k=orderF[i-joints-contacts];
                if(k>=s[12]) return false;
                unsigned index;
                std::memcpy(&index,tangent[k].prefix+0x7c,4);
                if(index>=contacts) return false;
                cmd={tangent+k,normals+index,solve_row};
                if(!Bind(i,cmd.normal->a)||!Bind(i,cmd.normal->b)) return false;
            }
            if(!Bind(i,cmd.row->a)||!Bind(i,cmd.row->b)) return false;
            ordered[i]=cmd;
        }
        for(unsigned i=0;i<total;++i) ++weight[Root(i)];
        unsigned load[2]{};
        for(unsigned i=0;i<total;++i) if(weight[i]) {
            lane[i]=load[0]>load[1];
            load[lane[i]]+=weight[i];
        }
        if(load[0]<total/4 || load[1]<total/4) {
            const bool contiguous=width>=128 && width*3>=total;
            if(steps>=4 && total>=256 && (contiguous || CollectSuffix(total))) {
                chain.width=width;
                chain.commands=contiguous ? ordered : batches[0].cmds;
                chain.total=total;
                chain.steps=steps;
                chain.control=control;
                return true;
            }
            connectedRefusals.fetch_add(1,std::memory_order_relaxed);
            return false;
        }
        for(auto& batch:batches) {
            batch.size=batch.raised=0; batch.iterations=steps; batch.control=control;
        }
        for(unsigned i=0;i<total;++i) {
            auto& batch=batches[lane[Root(i)]];
            batch.cmds[batch.size++]=ordered[i];
        }
        return true;
    }
};
bool __fastcall SolveComponents(unsigned* s,unsigned* info,void*** constraints,unsigned count) {
    const unsigned steps=info[5], control=_mm_getcsr();
    if((info[15]&0x101)!=0x100 || steps<4 || steps>256 || s[7]>1024 ||
       s[2]>1024 || s[12]>1024 || count>1024 || (control&0x1f80)!=0x1f80) return false;
    const unsigned total=s[7]+s[2]+s[12];
    if(total<128 || total>1024 || total*steps<3072 || (count&&!constraints)) return false;
    // Only the literal x86 'ret 12' callback is side-effect free.
    // Exclude non-normal time steps (native x87 load/store can raise flags).
    if(count && ((info[3]&0x7f800000)==0 || (info[3]&0x7f800000)==0x7f800000)) return false;
    for(unsigned i=0;i<count;++i) {
        const auto* fn=static_cast<const unsigned char*>((*reinterpret_cast<void***>(constraints[i]))[5]);
        if(fn[0]!=0xc2 || fn[1]!=12 || fn[2]!=0) {
            callbackRefusals.fetch_add(1,std::memory_order_relaxed);
            return false;
        }
    }
    if(!TryAcquireSRWLockExclusive(&routing)) return false;
    struct Release { ~Release(){ReleaseSRWLockExclusive(&routing);} } release;
    if(!routing_enabled) return false;
    // A group size is a scheduling hint only. A negative hit always runs
    // retail; a positive decision always requires a fresh dependency proof.
    struct Retry {
        uintptr_t solver;
        unsigned joints,contacts,friction,steps,delay,left;
    };
    static Retry history[32]{};
    const auto key=reinterpret_cast<uintptr_t>(s);
    auto& retry=history[((key>>4)^s[7]^(s[2]*17u)^(s[12]*7u))&31];
    if(retry.solver!=key || retry.joints!=s[7] || retry.contacts!=s[2] ||
       retry.friction!=s[12] || retry.steps!=steps)
        retry={key,s[7],s[2],s[12],steps,0,0};
    if(retry.left) { --retry.left; return false; }
    static ComponentPlan plan;
    if(!plan.Build(s,total,steps,control)) {
        retry.delay=retry.delay<64 ? retry.delay*2+1 : 127;
        retry.left=retry.delay;
        return false;
    }
    retry.left=retry.delay=0;
    const auto run=[](TKOM_Scheduler* pool,void* data){
        auto& planRef=*static_cast<ComponentPlan*>(data);
        if(planRef.chain.width) return planRef.chain.Run(pool);
        auto* work=planRef.batches;
        const TKOM_TaskDesc task{WorkerBatch,work,TKOM_PRIORITY_HIGH,0};
        if(!pool || !TKOM_GetWorkerCount(pool) ||
           TKOM_SubmitReusableTask(pool,&task,&row_task)!=TKOM_OK) return false;
        ComputeBatch(work[1]);
        TKOM_WaitGraph(row_task,UINT32_MAX);
        _mm_setcsr(_mm_getcsr()|work[0].raised);
        return true;
    };
    const auto result=borrow_sort_pool ? borrow_sort_pool(run,&plan) : NativePoolResult::unavailable;
    if(result!=NativePoolResult::unavailable) return result==NativePoolResult::eligible;
    if(!physics_scheduler) {
        TKOM_SchedulerConfig cfg{};
        cfg.struct_size=sizeof(cfg); cfg.worker_count=1;
        if(TKOM_CreateSchedulerForFamily(&cfg,TKOM_WORKER_PHYSICS,&physics_scheduler)!=TKOM_OK) return false;
    }
    return run(physics_scheduler,&plan);
}
// One classification per solve, before the iteration loop. No per-row probes.
volatile LONG noSimd=0, belowThreshold=0, largestSimd=0, candidates=0;
uint8_t* resumeSolve=nullptr;
__declspec(naked) void ClassifySolve() {
    __asm {
        cmp dword ptr [edx+14h],0
        jle done
        test dword ptr [edx+3Ch],100h
        jnz simdPath
        lock inc dword ptr [noSimd]
        jmp done
    simdPath:
        push eax
        push ecx
        mov ecx,[esi+1Ch]
        mov eax,[largestSimd]
    again:
        cmp ecx,eax
        jle classified
        lock cmpxchg dword ptr [largestSimd],ecx
        jne again
    classified:
        cmp ecx,2048
        jae large
        lock inc dword ptr [belowThreshold]
        jmp restoreRegs
    large:
        lock inc dword ptr [candidates]
    restoreRegs:
        pop ecx
        pop eax
        push eax
        push ecx
        push edx
        push dword ptr [ebp+1Ch]
        push dword ptr [ebp+18h]
        mov ecx,esi
        call SolveComponents
        test al,al
        pop edx
        pop ecx
        pop eax
        jz done
        mov [esp+0Ch],esi
        jmp dword ptr [finishSolve]
    done:
        cmp dword ptr [edx+14h],0
        mov [esp+0Ch],esi
        jmp dword ptr [resumeSolve]
    }
}
__declspec(naked) void RouteRows() {
    __asm {
        cmp dword ptr [esi+1Ch], 2048
        jb serial
        mov ecx, esi
        call ParallelRows
        test al, al
        jz serial
        mov edi, [esi+1Ch]
        imul ecx, edi, 0C0h
        mov [esp+1Ch], ecx
        jmp dword ptr [after_rows]
    serial:
        xor ecx,ecx
        mov [esp+1Ch],ecx
        jmp dword ptr [serial_rows]
    }
}

bool PrepareIterations(uint8_t* base) {
    auto* src = base+kIterations;
    std::array<uint8_t,1104> bytes{};
    std::memcpy(bytes.data(),src,bytes.size());
    for (unsigned pos : {42,50,625,703,724,839,847,1034,1042}) {
        uint32_t v;
        std::memcpy(&v,src+pos,4);
        v -= reinterpret_cast<uintptr_t>(base)-0x10000000;
        std::memcpy(bytes.data()+pos,&v,4);
    }
    const auto hash = [](const uint8_t* p, unsigned n) {
        uint64_t h=14695981039346656037ull;
        while(n--) h=(h ^ *p++)*1099511628211ull;
        return h;
    };
    if (hash(bytes.data(),1104)!=0xdb2d245612eec5dcull ||
        hash(base+0x35ce20,422)!=0xd2690ffce24ad9c4ull ||
        hash(base+0x35d2d0,493)!=0x6dcaa9243137bb31ull) return false;
    if (iteration_copy) return true;
    auto* copy = static_cast<uint8_t*>(VirtualAlloc(nullptr,1104,MEM_COMMIT|MEM_RESERVE,PAGE_READWRITE));
    if (!copy) return false;
    std::memcpy(copy,src,1104);
    for (unsigned rva : {0x359d12,0x359d80,0x359dfb,0x359e32,0x359eb0,0x359f22}) {
        unsigned pos = rva-kIterations+1;
        uint32_t rel;
        std::memcpy(&rel,src+pos,4);
        rel += reinterpret_cast<uintptr_t>(src)-reinterpret_cast<uintptr_t>(copy);
        std::memcpy(copy+pos,&rel,4);
    }
    auto* classify=copy+(0x359b48-kIterations);
    classify[0]=0xe9;
    const uint32_t delta=reinterpret_cast<uintptr_t>(&ClassifySolve)-reinterpret_cast<uintptr_t>(classify+5);
    std::memcpy(classify+1,&delta,4);
    resumeSolve=classify+8;
    finishSolve=copy+(0x359f53-kIterations);
    solve_contact=reinterpret_cast<SolveRow>(base+0x35ce20);
    auto* site = copy+(0x359cf9-kIterations);
    site[0]=0xe9;
    uint32_t rel = reinterpret_cast<uintptr_t>(&RouteRows)-reinterpret_cast<uintptr_t>(site+5);
    std::memcpy(site+1,&rel,4);
    DWORD old;
    if (!VirtualProtect(copy,1104,PAGE_EXECUTE_READ,&old) ||
        !FlushInstructionCache(GetCurrentProcess(),copy,1104)) {
        VirtualFree(copy,0,MEM_RELEASE);
        return false;
    }
    serial_rows=copy+(0x359d00-kIterations);
    after_rows=copy+(0x359d2b-kIterations);
    solve_row=reinterpret_cast<SolveRow>(base+0x35d2d0);
    iteration_copy=copy;
    return true;
}

void Reject(RejectReason reason) noexcept {
    rejected[static_cast<size_t>(reason)].fetch_add(1, std::memory_order_relaxed);
}

bool CanRecycleParent(const void* tree) {
    if (!tree) return false;
    const void* root = nullptr;
    const void* cached_parent = nullptr;
    const auto* fields = static_cast<const uint8_t*>(tree);
    std::memcpy(&root, fields, sizeof(root));
    std::memcpy(&cached_parent, fields + 0x04, sizeof(cached_parent));
    if (!root || cached_parent) return false;

    const void* second_child = nullptr;
    std::memcpy(&second_child, static_cast<const uint8_t*>(root) + 0x28, sizeof(second_child));
    // Removing a leaf from a multi-leaf tree saves precisely one parent.
    // Reinsertion always consumes that parent before the next iteration.
    return second_child != nullptr;
}

struct TreeWork {
    OptimizeTree optimize;
    void* tree;
    int32_t passes;
    uint32_t control;
    uint32_t raised = 0;
};

void MaintainFixedTree(void* context) noexcept {
    auto& work = *static_cast<TreeWork*>(context);
    const uint32_t previous = _mm_getcsr();
    _mm_setcsr(work.control);
    work.optimize(work.tree, work.passes);
    work.raised = _mm_getcsr() & kExceptionFlags;
    _mm_setcsr(previous);
}

// Retail collide frame. Both maintenance calls and the fixed-tree budget
// update have already completed on entry. The original code handles stage
// transfers, pair traversal, callbacks and the epilogue.
__declspec(naked) void __fastcall ResumeCollide(void*, void*, void*) {
    __asm {
        push ebx
        mov ebx, esp
        sub esp, 8
        and esp, 0FFFFFFF0h
        add esp, 4
        push ebp
        mov ebp, [ebx+4]
        mov [esp+4], ebp
        mov ebp, esp
        sub esp, 58h
        mov edx, [engine_cookie]
        mov eax, [edx]
        xor eax, ebp
        mov [ebp-4], eax
        mov eax, [ebx+8]
        push esi
        push edi
        mov edi, ecx
        mov [ebp-40h], eax
        mov [ebp-38h], edi
        lea ecx, [edi+4]
        mov [ebp-50h], ecx
        jmp dword ptr [collide_remainder]
    }
}

int32_t ReadSigned(const uint8_t* object, size_t offset) {
    int32_t value = 0;
    std::memcpy(&value, object + offset, sizeof(value));
    return value;
}

const uint8_t* PointerAt(const uint8_t* object, size_t offset) noexcept {
    const uint8_t* result;
    std::memcpy(&result, object + offset, sizeof(result));
    return result;
}

// Exact signed comparator from the retail quicksort at 0x31E1C0. A static
// first body has a negative island tag, in which case Bullet uses body B.
__forceinline int32_t IslandKey(const uint8_t* refs, unsigned index) noexcept {
    const auto* constraint = PointerAt(refs, index * 4);
    const auto first = ReadSigned(PointerAt(constraint, 0x14), 0xA8);
    return first < 0 ? ReadSigned(PointerAt(constraint, 0x18), 0xA8) : first;
}

// solveConstraints sorts the pointer array at 0x3613C7, constructs the
// callback at 0x3614D1 and consumes it synchronously at 0x36150C. Never cache
// pointers between callbacks. No manifolds, impulse or solver state touched.
unsigned __fastcall FindIslandRange(const uint8_t* callback, int32_t tag,
    const uint8_t** first) noexcept {
    const auto* refs = PointerAt(callback, 0x0C);
    const unsigned size = ReadSigned(callback, 0x10);
    unsigned lo = 0, hi = size;
    while (lo < hi) {
        const unsigned mid = lo + ((hi - lo) >> 1);
        if (IslandKey(refs, mid) < tag) lo = mid + 1;
        else hi = mid;
    }
    if (lo == size || IslandKey(refs, lo) != tag) {
        *first = nullptr;
        return 0;
    }
    const unsigned start = lo++;
    *first = refs + start * 4;
    hi = size;
    while (lo < hi) {
        const unsigned mid = lo + ((hi - lo) >> 1);
        if (IslandKey(refs, mid) <= tag) lo = mid + 1;
        else hi = mid;
    }
    return lo - start;
}

// Keep the native callback frame for both paths after the lookup. The
// original code appends to the three shared buffers or calls solveGroup
// once. It owns stack cleanup (ret 14h), x87 and all allocator callbacks.
__declspec(naked) void ProcessIsland() {
    __asm {
        mov edx, [esp+14h]
        test edx, edx
        js use_original
        cmp dword ptr [ecx+10h], 32
        jl use_original
        mov eax, [sorted_constraints]
        mov eax, [eax+4]
        cmp eax, [ecx+10h]
        jne use_original
        mov eax, [sorted_constraints]
        mov eax, [eax+0Ch]
        cmp eax, [ecx+0Ch]
        jne use_original
        push ebp
        mov ebp, esp
        sub esp, 10h
        push ebx
        push esi
        push edi
        mov edi, ecx
        mov [ebp-4], edi
        lea eax, [ebp-8]
        push eax
        call FindIslandRange
        mov [ebp+18h], eax
        jmp dword ptr [dispatch_island]
    use_original:
        jmp dword ptr [original_island]
    }
}

bool MatchesIsland(const uint8_t* base) {
    uint64_t hash = 14695981039346656037ull;
    for (unsigned i = 0; i < 0x110; ++i)
        hash = (hash ^ base[kProcessIsland + i]) * 1099511628211ull;
    return hash == 0x86FAB1E46F9470FEull &&
        PointerAt(base, 0x3613BD) == base + 0x515AD0 &&
        base[0x3613C7] == 0xE8 && ReadSigned(base, 0x3613C8) == 0x31E1C0 - 0x3613CC &&
        PointerAt(base, 0x36106B) == base + 0x3D7150;
}

int32_t Iterations(int32_t leaves, int32_t percentage) {
    // The retail imul truncates before the signed division.
    const uint32_t product = static_cast<uint32_t>(leaves) * static_cast<uint32_t>(percentage);
    int32_t truncated = 0;
    std::memcpy(&truncated, &product, sizeof(truncated));
    return truncated / 100 + 1;
}

bool TryMaintainBroadphase(uint8_t* broadphase) {
    const int32_t fixed_budget = ReadSigned(broadphase, 0x7C);
    if (fixed_budget <= 0) { Reject(RejectReason::Budget); return false; }
    const int32_t dynamic_passes = Iterations(ReadSigned(broadphase, 0x10), ReadSigned(broadphase, 0x70));
    const int32_t fixed_passes = Iterations(ReadSigned(broadphase, 0x38), ReadSigned(broadphase, 0x6C));
    if (dynamic_passes < kMinimumInlinePasses) { Reject(RejectReason::DynamicPasses); return false; }
    if (fixed_passes < kMinimumPasses) { Reject(RejectReason::FixedPasses); return false; }
    if (!CanRecycleParent(broadphase + 0x04) || !CanRecycleParent(broadphase + 0x2C)) {
        Reject(RejectReason::TreeGuard);
        return false;
    }
    if (!TryAcquireSRWLockExclusive(&routing)) { Reject(RejectReason::LockBusy); return false; }
    bool submitted = false;
    if (routing_enabled) {
        struct RoutingWork { uint8_t* broadphase; int32_t dynamic_passes; int32_t fixed_passes; };
        RoutingWork work{broadphase, dynamic_passes, fixed_passes};
        const auto run = [](TKOM_Scheduler* scheduler, void* raw) {
            const auto& input = *static_cast<const RoutingWork*>(raw);
            return TryMaintainTrees(scheduler, &maintenance_task, optimize_tree,
                input.broadphase + 0x04, input.dynamic_passes, input.broadphase + 0x2C, input.fixed_passes);
        };
        const auto pool = borrow_sort_pool ? borrow_sort_pool(run, &work) : NativePoolResult::unavailable;
        submitted = pool == NativePoolResult::eligible;
        if (pool == NativePoolResult::unavailable) {
            if (!physics_scheduler) {
                TKOM_SchedulerConfig config{};
                config.struct_size = sizeof(config);
                // The caller handles the dynamic tree concurrently.
                config.worker_count = 1;
                TKOM_CreateSchedulerForFamily(&config, TKOM_WORKER_PHYSICS, &physics_scheduler);
            }
            submitted = run(physics_scheduler, &work);
        }
    }
    ReleaseSRWLockExclusive(&routing);
    if (!submitted) { Reject(RejectReason::SubmitFailed); return false; }
    const int32_t remaining = fixed_budget > fixed_passes ? fixed_budget - fixed_passes : 0;
    std::memcpy(broadphase + 0x7C, &remaining, sizeof(remaining));
    delegated.fetch_add(1, std::memory_order_relaxed);
    return true;
}

void __fastcall CalculatePairs(void* broadphase, void*, void* dispatcher) {
    calls.fetch_add(1, std::memory_order_relaxed);
    if (!TryMaintainBroadphase(static_cast<uint8_t*>(broadphase))) {
        original_pairs(broadphase, dispatcher);
        return;
    }
    ResumeCollide(broadphase, nullptr, dispatcher);
    deferred_removal(broadphase, dispatcher);
}

bool MatchesRetail(const uint8_t* base) {
    // Reject the independently configurable maintenance-rate patch.
    constexpr uint8_t original_shift[]{0xC1, 0xFA, 0x05};
    constexpr uint8_t expected_collide[]{0x53, 0x8B, 0xDC, 0x83, 0xEC, 0x08};
    return base && std::memcmp(base + 0x32F1CC, original_shift, sizeof(original_shift)) == 0 &&
        std::memcmp(base + 0x32F160, expected_collide, sizeof(expected_collide)) == 0;
}

bool ExchangePairStep(void** slot, void* expected, void* desired) {
    DWORD protection = 0;
    if (!VirtualProtect(slot, sizeof(*slot), PAGE_READWRITE, &protection)) return false;
    const bool changed = InterlockedCompareExchangePointer(slot, desired, expected) == expected;
    DWORD ignored = 0;
    if (VirtualProtect(slot, sizeof(*slot), protection, &ignored)) return changed;
    if (changed) InterlockedCompareExchangePointer(slot, expected, desired);
    VirtualProtect(slot, sizeof(*slot), protection, &ignored);
    return false;
}

} // namespace

bool TryMaintainTrees(TKOM_Scheduler* scheduler, TKOM_TaskGraph** reusable_task,
    OptimizeTree optimize, void* dynamic_tree, int32_t dynamic_passes,
    void* fixed_tree, int32_t fixed_passes) {
    const uint32_t caller_control = _mm_getcsr();
    if (!reusable_task || !optimize || !scheduler || !TKOM_GetWorkerCount(scheduler) ||
        dynamic_tree == fixed_tree ||
        dynamic_passes < kMinimumInlinePasses || fixed_passes < kMinimumPasses ||
        (caller_control & kExceptionMasks) != kExceptionMasks ||
        !CanRecycleParent(dynamic_tree) || !CanRecycleParent(fixed_tree))
        return false;

    TreeWork work{optimize, fixed_tree, fixed_passes, caller_control};
    const TKOM_TaskDesc task{MaintainFixedTree, &work, TKOM_PRIORITY_HIGH, 0};
    if (TKOM_SubmitReusableTask(scheduler, &task, reusable_task) != TKOM_OK) return false;

    // Submission is the point of no return. Keep the dynamic tree on the
    // owner, overlapping the fixed tree up to the single collide barrier.
    optimize(dynamic_tree, dynamic_passes);
    dynamic_inline.fetch_add(1, std::memory_order_relaxed);
    TKOM_WaitGraph(*reusable_task, UINT32_MAX);
    _mm_setcsr(_mm_getcsr() | work.raised);
    return true;
}

#endif

void ReadBroadphaseReasons(uint32_t group, uint32_t& first, uint32_t& second,
    uint32_t& third) noexcept {
#if defined(_M_IX86)
    first = second = third = 0;
    if (group == 0) {
        first = rejected[static_cast<size_t>(RejectReason::Budget)].load(std::memory_order_relaxed);
        second = rejected[static_cast<size_t>(RejectReason::DynamicPasses)].load(std::memory_order_relaxed);
        third = rejected[static_cast<size_t>(RejectReason::FixedPasses)].load(std::memory_order_relaxed);
    } else if (group == 1) {
        first = rejected[static_cast<size_t>(RejectReason::TreeGuard)].load(std::memory_order_relaxed);
        second = rejected[static_cast<size_t>(RejectReason::LockBusy)].load(std::memory_order_relaxed);
        third = rejected[static_cast<size_t>(RejectReason::SubmitFailed)].load(std::memory_order_relaxed);
    } else if (group == 2) {
        first = solved_worker_batches.load(std::memory_order_relaxed);
        second = dynamic_inline.load(std::memory_order_relaxed);
        third = delegated.load(std::memory_order_relaxed);
    } else if (group==3) {
        first=noSimd; second=belowThreshold; third=largestSimd;
    } else if (group==4) {
        first=candidates; second=conflict; third=solved_worker_batches.load(std::memory_order_relaxed);
    } else if (group==5) {
        first=componentRuns.load(std::memory_order_relaxed);
        second=callbackRefusals.load(std::memory_order_relaxed);
        third=connectedRefusals.load(std::memory_order_relaxed);
    } else if(group==6) {
        first=chainRuns.load(std::memory_order_relaxed);
    }
#else
    (void)group; first = second = third = 0;
#endif
}

TKOM_Result ReadBroadphaseMaintenance(void* verified_module, uint32_t& enabled,
    uint32_t& total, uint32_t& parallel) {
#if defined(_M_IX86)
    const auto* base = static_cast<const uint8_t*>(verified_module);
    if (!base) return TKOM_ERROR_INCOMPATIBLE_HOST;
    const auto* target = *reinterpret_cast<void* volatile const*>(base + kPairSlot);
    if (target != base + kCalculatePairs && target != reinterpret_cast<void*>(&CalculatePairs))
        return TKOM_ERROR_BUSY;
    enabled = target == reinterpret_cast<void*>(&CalculatePairs);
    if (*reinterpret_cast<void* volatile const*>(base+kIterationSlot) !=
        (enabled ? iteration_copy : base+kIterations)) return TKOM_ERROR_BUSY;
    const auto* island = *reinterpret_cast<void* volatile const*>(base + kProcessIslandSlot);
    if (island != (enabled ? reinterpret_cast<const void*>(&ProcessIsland) : base + kProcessIsland))
        return TKOM_ERROR_BUSY;
    total = calls.load(std::memory_order_relaxed);
    parallel = delegated.load(std::memory_order_relaxed);
    return TKOM_OK;
#else
    (void)verified_module; (void)enabled; (void)total; (void)parallel;
    return TKOM_ERROR_NOT_SUPPORTED;
#endif
}

TKOM_Result SetBroadphaseMaintenance(void* verified_module, bool enabled, BorrowNativePool borrow) {
#if defined(_M_IX86)
    auto* base = static_cast<uint8_t*>(verified_module);
    uint32_t active = 0, total = 0, parallel = 0;
    const auto state = ReadBroadphaseMaintenance(base, active, total, parallel);
    if (state != TKOM_OK || (active != 0) == enabled) return state;
    auto** slot = reinterpret_cast<void**>(base + kPairSlot);
    auto* original = base + kCalculatePairs;
    auto* hook = reinterpret_cast<void*>(&CalculatePairs);
    auto** island_slot = reinterpret_cast<void**>(base + kProcessIslandSlot);
    auto* island_hook = reinterpret_cast<void*>(&ProcessIsland);
    auto** iter_slot = reinterpret_cast<void**>(base+kIterationSlot);
    if (enabled) {
        if (!MatchesRetail(base) || !MatchesIsland(base) ||
            (original_pairs && original_pairs != reinterpret_cast<NativePairStep>(original)))
            return TKOM_ERROR_INCOMPATIBLE_HOST;
        TKOM_CpuTopology topology{};
        topology.struct_size = sizeof(topology);
        if (TKOM_GetCpuTopology(&topology) != TKOM_OK || topology.physical_cores < 2)
            return TKOM_ERROR_NOT_SUPPORTED;

        // These are immutable for the life of the pinned runtime. A call
        // which fetched the former slot value can safely finish after disable.
        if (!original_pairs) {
            original_pairs = reinterpret_cast<NativePairStep>(original);
            deferred_removal = reinterpret_cast<NativePairStep>(base + 0x32F4E0);
            optimize_tree = reinterpret_cast<OptimizeTree>(base + kOptimizeTree);
            engine_cookie = reinterpret_cast<const uint32_t*>(base + 0x490004);
            collide_remainder = base + kCollideRemainder;
            original_island = base + kProcessIsland;
            dispatch_island = base + kIslandDispatch;
            sorted_constraints = base + 0x515AD0;
        }
        if (!PrepareIterations(base)) return TKOM_ERROR_INCOMPATIBLE_HOST;
        AcquireSRWLockExclusive(&routing);
        borrow_sort_pool = borrow;
        routing_enabled = ExchangePairStep(island_slot, base + kProcessIsland, island_hook);
        bool recovered = true;
        if (routing_enabled && !ExchangePairStep(slot, original, hook)) {
            recovered = ExchangePairStep(island_slot, island_hook, base + kProcessIsland);
            routing_enabled = false;
        }
        if (routing_enabled && !ExchangePairStep(iter_slot,base+kIterations,iteration_copy)) {
            recovered = ExchangePairStep(slot,hook,original);
            recovered = ExchangePairStep(island_slot,island_hook,base+kProcessIsland) && recovered;
            routing_enabled = false;
        }
        const auto result = routing_enabled ? TKOM_OK : recovered ? TKOM_ERROR_BUSY : TKOM_ERROR_INTERNAL;
        ReleaseSRWLockExclusive(&routing);
        return result;
    }

    if (!ExchangePairStep(slot, hook, original)) return TKOM_ERROR_BUSY;
    if (!ExchangePairStep(island_slot, island_hook, base + kProcessIsland)) {
        return ExchangePairStep(slot, original, hook) ? TKOM_ERROR_BUSY : TKOM_ERROR_INTERNAL;
    }
    if (!ExchangePairStep(iter_slot,iteration_copy,base+kIterations)) {
        ExchangePairStep(island_slot,base+kProcessIsland,island_hook);
        ExchangePairStep(slot,original,hook);
        return TKOM_ERROR_BUSY;
    }
    AcquireSRWLockExclusive(&routing);
    routing_enabled = false;
    if (row_task) TKOM_DestroyGraph(row_task);
    row_task = nullptr;
    if (maintenance_task) TKOM_DestroyGraph(maintenance_task);
    maintenance_task = nullptr;
    if (physics_scheduler) TKOM_DestroyScheduler(physics_scheduler);
    physics_scheduler = nullptr;
    ReleaseSRWLockExclusive(&routing);
    return TKOM_OK;
#else
    (void)verified_module; (void)enabled; (void)borrow;
    return TKOM_ERROR_NOT_SUPPORTED;
#endif
}

} // namespace tkom::bullet
