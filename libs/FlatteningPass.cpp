/*
 * AhxFlattening —— LLVM 17 控制流平坦化 pass(opt 插件形式)
 *
 * <h3>为什么是独立插件而不是改 zig</h3>
 *
 * zig 从头到尾都是静态链接 + stripped, 导出的 LLVM 动态符号实测是 0 个
 * (0.12 / 0.16 都一样),因此任何 pass plugin 都加载失败:
 *     error: unable to load plugin: 'Dynamic loading not supported'
 * 官方 opt 导出了 2.6 万个 llvm:: 符号, -load-pass-plugin 正常工作。
 *
 * 所以流水线是:
 *   NOBF C++ --[zig 0.12 -emit-llvm]--> .bc
 *            --[opt-17 -load-pass-plugin=... -passes=ahx-fla]--> .bc
 *            --[zig 0.12 -target ...]--> .so / .dll
 *
 * <h3>为什么必须在 bitcode 层做,而不是 Java 字节码层</h3>
 *
 * NOBF 是把 JVM 指令**逐条**翻成 C++ 的,每条后面跟着
 *     if (env->ExceptionCheck()) { return (void) 0; }
 * 若先在字节码层把控制流打散成 switch(state),这些 return 会直接跳出
 * 状态机 —— 流程断掉、局部引用泄漏。到了 IR 层,C++ 已是完整程序,
 * 状态机在 LLVM 语义下自洽。
 *
 * <h3>结构</h3>
 *
 * <pre>
 *   entry:     alloca state; state = id(B0); br dispatch     (entry 永不作为 case)
 *   dispatch:  t = ((state * MUL) + ADD) ^ XOR
 *              switch t { case enc(id_i): B_i ; default: trap }
 *   B_i:       ...原内容... ; state = id(B_next); br dispatch
 *              (跨块跳转经由 trampoline,保持目标块的 PHI 前驱集合不变)
 * </pre>
 *
 * <h3>四个实测踩过的坑</h3>
 *
 * 1. entry 不能有前驱。若不先 split 出独立入口,而让 entry 兼任 case,
 *    立刻报 "Entry block to function must not have predecessors"。
 * 2. 只 split 不够 —— 原函数里"前驱块定义、后继块使用"的 SSA 值在平坦化后
 *    不再被支配,报 "Instruction does not dominate all uses"。
 *    **必须先跑 reg2mem**(见 shouldFlatten 上方的说明与 pipeline 用法)。
 * 3. 状态 alloca 必须落在 entry 的第一条指令,否则 case 块读不到它。
 * 4. 跨块边必须经 trampoline。直接改 terminator 的 successor 会改变目标块
 *    的 PHI 前驱集合,已有 PHI 全部失效。
 */

#include "llvm/IR/Constants.h"
#include "llvm/IR/DerivedTypes.h"
#include "llvm/IR/Function.h"
#include "llvm/IR/IRBuilder.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/Module.h"
#include "llvm/IR/PassManager.h"
#include "llvm/Passes/PassBuilder.h"
#include "llvm/Passes/PassPlugin.h"
#include "llvm/Support/raw_ostream.h"

#include <cstdint>
#include <map>
#include <random>
#include <vector>

using namespace llvm;

namespace {

static bool shouldFlatten(const Function &F) {
    if (F.isDeclaration() || F.empty()) {
        return false;
    }
    if (F.isVarArg()) {
        return false;
    }
    // 块太少:2~3 个块本来就是直线或单分支,平坦化没有隐藏价值,
    // 白白付出 switch 分发开销。
    if (F.size() < 3) {
        return false;
    }
    // setjmp/longjmp 依赖真实栈帧原样保留,平坦化会把落点改掉。
    // 注意不要在这里查 isIntrinsic():setjmp/longjmp 是普通 libc 函数。
    // 也不要排除 alloca —— NOBF 生成的函数几乎每个都有,排除等于不做事。
    for (const BasicBlock &BB : F) {
        // 含异常处理的函数直接放过。
        //
        // invoke 的 unwind 目标**必须**是一条 landingpad 指令(或 catchswitch),
        // 而平坦化会把所有后继改成 trampoline,于是报
        //     The unwind destination does not have an exception handling
        //     instruction!
        //
        // 理论上可以把 landingpad 块也纳入状态机,但调用栈展开
        // (personality / cleanup / catch 的匹配)依赖异常表的**结构**
        // 而不是执行顺序,改造面太大、风险远高于收益。
        // NOBF 生成的代码里 invoke 很常见(std::unordered_set / std::mutex
        // 都会产生),所以这个判断是必需的。
        if (BB.isEHPad()) {
            return false;
        }
        for (const Instruction &I : BB) {
            if (isa<InvokeInst>(I) || isa<LandingPadInst>(I)
                || isa<CatchSwitchInst>(I) || isa<CatchPadInst>(I)
                || isa<CleanupPadInst>(I)) {
                return false;
            }
            const auto *CB = dyn_cast<CallBase>(&I);
            if (!CB) {
                continue;
            }
            const Function *Callee = CB->getCalledFunction();
            if (!Callee) {
                continue;
            }
            const StringRef N = Callee->getName();
            if (N.contains("setjmp") || N.contains("longjmp")
                || N.contains("stacksave") || N.contains("stackrestore")) {
                return false;
            }
        }
    }
    return true;
}

class Flattener {
public:
    Flattener(Function &F, uint64_t Seed)
        : F(F), Ctx(F.getContext()), Rng(Seed ^ fnv1a(F.getName())) {}

    bool run() {
        BasicBlock &Entry = F.getEntryBlock();
        Type *I64 = Type::getInt64Ty(Ctx);

        // ---- 1. 拆出独立入口 ----
        //
        // 拆分点取"第一条非 alloca 的指令":
        //   entry 保留**全部** alloca(它们在 LLVM 里必须支配所有块,
        //         而且每次函数调用只执行一次 —— 跟着控制流跑就错了)
        //   body  接过其余全部内容
        //
        // ⚠ 不能用 getFirstNonPHIOrDbgOrAlloca():它跳过 alloca 没错,但如果
        //   函数里的 alloca 不在最前面(reg2mem 会产生这种形状),那它返回的
        //   位置前面还夹着 alloca,split 之后那些 alloca 就跑到 body 里了,
        //   于是 body 里的使用者不再被支配 —— 实测报的正是
        //       %11 = extractvalue ...       ; 定义在 body
        //       store i32 %11, ptr %3        ; 也在 body,但 %3(alloca) 在别处
        //   所以这里自己找:跳过开头的 alloca / PHI / dbg,停在第一条"真"指令。
        Instruction *SplitAt = &Entry.front();
        while (SplitAt && !SplitAt->isTerminator()
               && (isa<AllocaInst>(SplitAt) || isa<PHINode>(SplitAt)
                   || SplitAt->isDebugOrPseudoInst())) {
            SplitAt = SplitAt->getNextNode();
        }

        // 找不到可拆的位置(整个块都是 alloca/调试指令 + terminator),
        // 说明函数体已经全被优化掉,没什么可平坦化的。
        if (!SplitAt || SplitAt->isTerminator()) {
            return false;
        }
        BasicBlock *Body = Entry.splitBasicBlock(SplitAt, "ahx.body");

        // ---- 2. 状态变量(entry 最前面) ----
        IRBuilder<> EB(&Entry, Entry.begin());
        Value *State = EB.CreateAlloca(I64, nullptr, "ahx.state");

        // ---- 3. 分发器 ----
        BasicBlock *Dispatch = BasicBlock::Create(Ctx, "ahx.dispatch", &F,
                                                 Body->getNextNode());

        // ---- 4. 待平坦化的块集合 ----
        //
        // 顺序:B0 = Body(原 entry 的正文), 之后是原函数其余块。
        // **Entry 本身不在集合里** —— 它是唯一的入口,不能成为 switch 目标。
        std::vector<BasicBlock *> Cases;
        Cases.push_back(Body);
        for (BasicBlock &BB : F) {
            if (&BB == &Entry || &BB == Body || &BB == Dispatch) {
                continue;
            }
            // 跳过后续新建的辅助块(此刻还不存在,但保险起见按名字过滤)
            if (BB.getName().starts_with("ahx.")) {
                continue;
            }
            Cases.push_back(&BB);
        }
        if (Cases.size() < 2) {
            return false;
        }

        std::map<BasicBlock *, uint64_t> Id;
        for (size_t i = 0; i < Cases.size(); ++i) {
            Id[Cases[i]] = i + 1;      // 从 1 开始,0 留给"非法"
        }

        // 编码:MUL 取奇数保证双射,ADD/XOR 任意
        const uint64_t MUL = Rng() | 1ULL;
        const uint64_t ADD = Rng();
        const uint64_t XOR = Rng();
        auto enc = [&](uint64_t v) -> uint64_t { return (v * MUL + ADD) ^ XOR; };

        // ---- 5. 先把所有后继映射成 trampoline ----
        //
        // 必须在**改写**之前把原始边全部记录下来,否则改到一半再取
        // getSuccessor 拿到的是已经换过的跳板块。
        std::map<std::pair<BasicBlock *, BasicBlock *>, BasicBlock *> Tramp;
        auto trampolineFor = [&](BasicBlock *to) -> BasicBlock * {
            auto It = Tramp.find({nullptr, to});
            if (It != Tramp.end()) {
                return It->second;
            }
            BasicBlock *TB = BasicBlock::Create(Ctx, "ahx.tramp", &F);
            IRBuilder<> B(TB);
            B.CreateStore(ConstantInt::get(I64, Id.at(to)), State);
            B.CreateBr(Dispatch);
            Tramp[{nullptr, to}] = TB;
            return TB;
        };

        // 收集每条边的 (前驱, 后继),然后统一改写
        std::vector<std::tuple<BasicBlock *, unsigned, BasicBlock *>> Edges;
        for (BasicBlock *BB : Cases) {
            Instruction *T = BB->getTerminator();
            if (!T) {
                continue;
            }
            for (unsigned i = 0; i < T->getNumSuccessors(); ++i) {
                BasicBlock *To = T->getSuccessor(i);
                // 后继必须是集合内的块;指向集合外的边(比如已经 ret 的)
                // 不该出现,但出现了也不处理,交给后面的 verify 报错。
                if (!Id.count(To)) {
                    continue;
                }
                Edges.emplace_back(BB, i, To);
            }
        }
        for (auto &E : Edges) {
            BasicBlock *From = std::get<0>(E);
            unsigned Idx = std::get<1>(E);
            BasicBlock *To = std::get<2>(E);
            From->getTerminator()->setSuccessor(Idx, trampolineFor(To));
        }

        // ---- 6. entry: 设初值 + 跳分发器 ----
        {
            // split 之后 entry 的 terminator 是 br Body,替换掉
            Entry.getTerminator()->eraseFromParent();
            IRBuilder<> B(&Entry, Entry.end());
            B.CreateStore(ConstantInt::get(I64, Id.at(Body)), State);
            B.CreateBr(Dispatch);
        }

        // ---- 7. 分发器本体 ----
        {
            BasicBlock *Trap = BasicBlock::Create(Ctx, "ahx.trap", &F);
            {
                IRBuilder<> B(Trap);
                B.CreateCall(Intrinsic::getDeclaration(F.getParent(), Intrinsic::trap),
                             {}, "");
                B.CreateUnreachable();
            }

            IRBuilder<> B(Dispatch);
            Value *S = B.CreateLoad(I64, State, "ahx.s");
            Value *M = B.CreateMul(S, ConstantInt::get(I64, MUL), "ahx.m");
            Value *A = B.CreateAdd(M, ConstantInt::get(I64, ADD), "ahx.a");
            Value *X = B.CreateXor(A, ConstantInt::get(I64, XOR), "ahx.x");

            SwitchInst *SW = B.CreateSwitch(X, Trap, (unsigned)Cases.size());
            for (BasicBlock *BB : Cases) {
                SW->addCase(cast<ConstantInt>(
                                    ConstantInt::get(I64, enc(Id.at(BB)))),
                            BB);
            }
        }

        return true;
    }

private:
    Function &F;
    LLVMContext &Ctx;
    std::mt19937_64 Rng;

    static uint64_t fnv1a(StringRef S) {
        uint64_t H = 0xCBF29CE484222325ULL;
        for (char C : S) {
            H ^= static_cast<uint8_t>(C);
            H *= 0x100000001B3ULL;
        }
        return H;
    }
};

struct FlatteningPass : PassInfoMixin<FlatteningPass> {
    PreservedAnalyses run(Function &F, FunctionAnalysisManager &) {
        if (!shouldFlatten(F)) {
            return PreservedAnalyses::all();
        }
        Flattener FL(F, 0x2545F4914F6CDD1DULL);
        if (!FL.run()) {
            return PreservedAnalyses::all();
        }
        return PreservedAnalyses::none();
    }
    static bool isRequired() { return true; }
};

} // namespace

extern "C" LLVM_ATTRIBUTE_WEAK ::llvm::PassPluginLibraryInfo
llvmGetPassPluginInfo() {
    return {LLVM_PLUGIN_API_VERSION, "AhxFlattening", "0.3",
            [](PassBuilder &PB) {
                PB.registerPipelineParsingCallback(
                        [](StringRef Name, FunctionPassManager &FPM,
                           ArrayRef<PassBuilder::PipelineElement>) {
                            if (Name == "ahx-fla") {
                                FPM.addPass(FlatteningPass());
                                return true;
                            }
                            return false;
                        });
            }};
}
