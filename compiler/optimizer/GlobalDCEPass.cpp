#include "GlobalDCEPass.hpp"
#include "compiler/ir/IRInstruction.hpp"
#include "compiler/ir/IRValue.hpp"
#include <queue>
#include <unordered_map>
#include <unordered_set>

namespace sph {

bool GlobalDCEPass::runOnModule(IRModule& module) {
    if (!module.getFunction("main")) {
        return false;
    }

    std::unordered_map<std::string, const IRFunction*> fnByName;
    fnByName.reserve(module.getFunctions().size());
    for (const auto& fn : module.getFunctions()) {
        if (fn && !fn->getName().empty()) {
            fnByName.emplace(fn->getName(), fn.get());
        }
    }

    std::unordered_set<std::string> reachable;
    std::queue<std::string> worklist;
    auto markReachable = [&](const std::string& name) {
        if (!name.empty() && reachable.insert(name).second) {
            worklist.push(name);
        }
    };

    markReachable("main");
    for (const auto& vt : module.getVTables()) {
        for (const auto& fnName : vt.functionNames) {
            markReachable(fnName);
        }
    }

    while (!worklist.empty()) {
        std::string curName = std::move(worklist.front());
        worklist.pop();
        auto it = fnByName.find(curName);
        if (it == fnByName.end() || !it->second || it->second->isDeclaration()) {
            continue;
        }
        const IRFunction* fn = it->second;
        for (const auto& bb : fn->getBlocks()) {
            if (!bb) continue;
            for (const auto& inst : bb->getInstructions()) {
                if (!inst) continue;
                if (const auto* call = dynamic_cast<const CallInst*>(inst.get())) {
                    if (!call->isIndirect()) {
                        markReachable(call->getCallee());
                    }
                }
                for (const IRValue* op : getInstructionOperands(*inst)) {
                    if (const auto* cg = dynamic_cast<const ConstantGlobal*>(op)) {
                        markReachable(cg->getGlobalName());
                    }
                }
            }
        }
    }

    auto& funcs = module.getFunctions();
    const size_t beforeCount = funcs.size();
    std::erase_if(funcs, [&](const std::unique_ptr<IRFunction>& fn) {
        if (!fn) return true;
        return !reachable.contains(fn->getName());
    });
    return funcs.size() != beforeCount;
}

} // namespace sph

