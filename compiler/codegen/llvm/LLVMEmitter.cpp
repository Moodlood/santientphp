#include "LLVMEmitter.hpp"
#include "compiler/Version.hpp"
#include "compiler/ir/IRBasicBlock.hpp"
#include "compiler/ir/IRFunction.hpp"
#include "compiler/ir/IRInstruction.hpp"
#include <algorithm>
#include <cctype>
#include <functional>
#include <iostream>
#include <unordered_set>

namespace sph {

bool LLVMEmitter::isAggregateType(const Type& type) noexcept {
    TypeKind k = type.getKind();
    return k == TypeKind::Struct || k == TypeKind::Class || k == TypeKind::Union ||
           k == TypeKind::Array || k == TypeKind::Slice || k == TypeKind::Interface ||
           k == TypeKind::Option || k == TypeKind::Result || k == TypeKind::Closure ||
           k == TypeKind::String || k == TypeKind::StringBuf || k == TypeKind::FmtBuf;
}

size_t LLVMEmitter::getAggregateByteSize(const Type& type) noexcept {
    if (type.isSlice() || type.isInterface()) {
        return std::max<size_t>(16, type.getSize());
    }
    return type.getSize();
}

std::string LLVMEmitter::mapValueType(const Type& type) {
    if (isAggregateType(type)) {
        return "ptr";
    }
    return mapType(type);
}

std::string LLVMEmitter::mapType(const Type& type) {
    switch (type.getKind()) {
        case TypeKind::Void:     return "void";
        case TypeKind::I32:      return "i32";
        case TypeKind::I64:      return "i64";
        case TypeKind::F32:      return "float";
        case TypeKind::F64:      return "double";
        case TypeKind::Bool:      return "i1";
        case TypeKind::String:    return "{ ptr, i64 }";
        case TypeKind::StringBuf: return "{ ptr, i64, i64 }";
        case TypeKind::FmtBuf:    return "{ [512 x i8], i64 }";
        case TypeKind::Function:  return "ptr";
        case TypeKind::Closure:  return "{ ptr, ptr }";
        case TypeKind::Struct:   return "%struct." + static_cast<const StructType&>(type).getName();
        case TypeKind::Class:     return "%class." + static_cast<const StructType&>(type).getName();
        case TypeKind::Union:     return "[" + std::to_string(type.getSize()) + " x i8]";
        case TypeKind::U8:        return "i8";
        case TypeKind::U16:       return "i16";
        case TypeKind::U32:       return "i32";
        case TypeKind::U64:       return "i64";
        case TypeKind::Usize:     return "i64";
        case TypeKind::Slice:     return "{ ptr, i32 }";
        case TypeKind::Interface: return "{ ptr, ptr }";
        case TypeKind::Enum:      return "i32";
        case TypeKind::Array: {
            const auto& arr = static_cast<const ArrayType&>(type);
            return "[" + std::to_string(arr.getElementCount()) + " x " + mapType(*arr.getElementType()) + "]";
        }
        case TypeKind::Result:
        case TypeKind::Option:    return "[" + std::to_string(std::max<size_t>(1, type.getSize())) + " x i8]";
        case TypeKind::Pointer:
        case TypeKind::Rc:
        case TypeKind::Arc:
        case TypeKind::Box:
        case TypeKind::Arena:
        case TypeKind::Vector:
        case TypeKind::Dynamic:   return "ptr";
        case TypeKind::Error:
        case TypeKind::Unknown:  return "void";
    }
    return "void";
}

std::string LLVMEmitter::formatValue(const IRValue& val) const {
    if (val.isConstant()) {
        if (const auto* global = dynamic_cast<const ConstantGlobal*>(&val)) {
            return "@" + global->getGlobalName();
        }
        if (const auto* str = dynamic_cast<const ConstantString*>(&val)) {
            auto it = m_stringLabels.find(str->getValue());
            if (it != m_stringLabels.end()) {
                return it->second;
            }
            return "null";
        }
        const auto& ty = val.getType();
        if (ty && ty->isBoolean()) {
            return (val.getName() == "true") ? "1" : "0";
        }
        if (ty && ty->isFloatingPoint()) {
            std::string s = val.getName();
            if (s.find('.') == std::string::npos && s.find('e') == std::string::npos &&
                s.find('E') == std::string::npos && s.rfind("0x", 0) != 0) {
                s += ".0";
            }
            return s;
        }
        if (ty && (ty->isPointer() || ty->isRc() || ty->isArc() || ty->isBox() ||
                   ty->isArena() || ty->isVector() || ty->isDynamic() ||
                   ty->isFunction() || isAggregateType(*ty))) {
            if (const auto* ci = dynamic_cast<const ConstantInt*>(&val)) {
                if (ci->getValue() == 0) return "null";
                return "inttoptr (i64 " + std::to_string(ci->getValue()) + " to ptr)";
            }
            if (val.getName() == "0" || val.getName() == "null") return "null";
        }
        return val.getName();
    }

    auto it = m_localNames.find(&val);
    if (it != m_localNames.end()) {
        return it->second;
    }

    if (!val.getName().empty() && val.getName().front() != '%') {
        return "%" + val.getName();
    }
    return val.getName();
}

std::string LLVMEmitter::getValueLlvmType(const IRValue& val) const {
    if (val.isConstant()) {
        if (dynamic_cast<const ConstantGlobal*>(&val) || dynamic_cast<const ConstantString*>(&val)) {
            return "ptr";
        }
    }
    if (val.isInstruction()) {
        const auto& inst = static_cast<const IRInstruction&>(val);
        switch (inst.getOpcode()) {
            case IROpcode::Alloca:
            case IROpcode::GetElementPtr:
            case IROpcode::GetFieldPtr:
            case IROpcode::AddressOf:
                return "ptr";
            default:
                break;
        }
    }
    if (val.getType()) {
        return mapValueType(*val.getType());
    }
    return "ptr";
}

std::string LLVMEmitter::ensurePtrOperand(const IRValue& val) {
    std::string formatted = formatValue(val);
    std::string ty = getValueLlvmType(val);
    if (ty == "ptr") {
        return formatted;
    }
    std::string tmp = "%__llvm_ptr." + std::to_string(m_castTmpCounter++);
    if (ty == "void") {
        return "null";
    }
    m_out << tmp << " = inttoptr " << ty << " " << formatted << " to ptr\n  ";
    return tmp;
}

std::string LLVMEmitter::formatBlockName(const IRBasicBlock* bb) const {
    if (!bb) return "entry";
    auto it = m_bbNames.find(bb);
    if (it != m_bbNames.end()) {
        return it->second;
    }
    return bb->getName().empty() ? std::string("bb") : bb->getName();
}

void LLVMEmitter::emit(const IRModule& module) {
    m_out << "; ModuleID = '" << module.getName() << "'\n";
    m_out << "target datalayout = \"" << m_target.getDataLayout() << "\"\n";
    m_out << "target triple = \"" << m_target.getLLVMTriple() << "\"\n\n";

    std::unordered_set<std::string> visitedTypeDefs;
    std::vector<const StructType*> orderedTypeDefs;
    std::function<void(const std::shared_ptr<Type>&)> collectTypeDefs = [&](const std::shared_ptr<Type>& t) {
        if (!t) return;
        if (t->isPointer()) {
            collectTypeDefs(std::static_pointer_cast<PointerType>(t)->getPointeeType());
            return;
        }
        if (t->isArray()) {
            collectTypeDefs(std::static_pointer_cast<ArrayType>(t)->getElementType());
            return;
        }
        if (t->isStruct() || t->isClass()) {
            const auto* st = static_cast<const StructType*>(t.get());
            std::string llvmName = mapType(*t);
            if (!visitedTypeDefs.insert(llvmName).second) return;
            for (const auto& m : st->getMembers()) {
                collectTypeDefs(m.type);
            }
            orderedTypeDefs.push_back(st);
        }
    };
    for (const auto& fn : module.getFunctions()) {
        collectTypeDefs(fn->getReturnType());
        for (const auto& p : fn->getParameters()) {
            collectTypeDefs(p->getType());
        }
        for (const auto& bb : fn->getBlocks()) {
            for (const auto& inst : bb->getInstructions()) {
                collectTypeDefs(inst->getType());
                if (inst->getOpcode() == IROpcode::Alloca) {
                    collectTypeDefs(static_cast<const AllocaInst*>(inst.get())->getAllocatedType());
                }
                for (const auto* op : getInstructionOperands(*inst)) {
                    if (op) collectTypeDefs(op->getType());
                }
            }
        }
    }
    for (const auto* st : orderedTypeDefs) {
        std::string llvmName = mapType(*st);
        m_out << llvmName << " = type { ";
        const auto& members = st->getMembers();
        for (size_t i = 0; i < members.size(); ++i) {
            if (i > 0) m_out << ", ";
            m_out << mapType(*members[i].type);
        }
        m_out << " }\n";
    }
    if (!orderedTypeDefs.empty()) {
        m_out << "\n";
    }

    for (const auto& vt : module.getVTables()) {
        m_out << "@" << vt.name << " = constant [" << vt.functionNames.size() << " x ptr] [";
        for (size_t i = 0; i < vt.functionNames.size(); ++i) {
            if (i > 0) m_out << ", ";
            m_out << "ptr @" << vt.functionNames[i];
        }
        m_out << "]\n";
    }
    if (!module.getVTables().empty()) {
        m_out << "\n";
    }

    m_stringLabels.clear();
    std::vector<std::pair<std::string, std::string>> orderedStrings;
    for (const auto& fn : module.getFunctions()) {
        for (const auto& bb : fn->getBlocks()) {
            for (const auto& inst : bb->getInstructions()) {
                for (const auto* op : getInstructionOperands(*inst)) {
                    if (const auto* str = dynamic_cast<const ConstantString*>(op)) {
                        if (m_stringLabels.find(str->getValue()) == m_stringLabels.end()) {
                            std::string lbl = "@.str." + std::to_string(orderedStrings.size());
                            m_stringLabels[str->getValue()] = lbl;
                            orderedStrings.emplace_back(lbl, str->getValue());
                        }
                    }
                }
            }
        }
    }
    for (const auto& [lbl, val] : orderedStrings) {
        size_t byteLen = val.size() + 1;
        m_out << lbl << " = private unnamed_addr constant [" << byteLen << " x i8] c\"";
        static const char hexDigits[] = "0123456789ABCDEF";
        for (unsigned char c : val) {
            if (c < 0x20 || c >= 0x7f || c == '"' || c == '\\') {
                m_out << '\\' << hexDigits[(c >> 4) & 0xf] << hexDigits[c & 0xf];
            } else {
                m_out << static_cast<char>(c);
            }
        }
        m_out << "\\00\", align 1\n";
    }
    if (!orderedStrings.empty()) {
        m_out << "\n";
    }

    // Runtime declarations
    m_out << "declare void @llvm.memcpy.p0.p0.i64(ptr noalias writeonly, ptr noalias readonly, i64, i1 immarg)\n";
    m_out << "declare void @sph_println_i32(i32)\n";
    m_out << "declare void @sph_println_i64(i64)\n";
    m_out << "declare void @sph_println_f32(float)\n";
    m_out << "declare void @sph_println_f64(double)\n";
    m_out << "declare void @sph_println_bool(i32)\n";
    m_out << "declare void @sph_println_string(ptr)\n";
    m_out << "declare void @sph_println_str_slice(ptr, i64)\n";
    m_out << "declare void @sph_echo_str_slice(ptr, i64)\n";
    m_out << "declare i32 @sph_string_slice_eq(ptr, i64, ptr, i64)\n";
    m_out << "declare ptr @sph_string_slice_concat(ptr, i64, ptr, i64)\n";
    m_out << "declare ptr @sph_string_append_len(ptr, i64, ptr, i64)\n";
    m_out << "declare ptr @sph_string_concat_n(i32, ptr, ptr)\n";
    m_out << "declare ptr @sph_value_create_string_len(ptr, i64)\n";
    m_out << "declare void @sph_string_buf_init(ptr)\n";
    m_out << "declare void @sph_string_buf_init_with_cap(ptr, i64)\n";
    m_out << "declare void @sph_string_buf_from_str(ptr, ptr, i64)\n";
    m_out << "declare void @sph_string_buf_push_str(ptr, ptr, i64)\n";
    m_out << "declare void @sph_string_buf_push_byte(ptr, i8)\n";
    m_out << "declare void @sph_string_buf_push_char(ptr, i32)\n";
    m_out << "declare void @sph_string_buf_push_i32(ptr, i32)\n";
    m_out << "declare void @sph_string_buf_push_i64(ptr, i64)\n";
    m_out << "declare void @sph_string_buf_push_f64(ptr, double)\n";
    m_out << "declare void @sph_string_buf_push_bool(ptr, i32)\n";
    m_out << "declare void @sph_string_buf_clear(ptr)\n";
    m_out << "declare void @sph_string_buf_clone(ptr, ptr)\n";
    m_out << "declare void @sph_string_buf_drop(ptr)\n";
    m_out << "declare ptr @sph_string_buf_cstr(ptr)\n";
    m_out << "declare i64 @sph_fmt_append_bytes(ptr, i64, i64, ptr, i64)\n";
    m_out << "declare i64 @sph_fmt_append_cstr(ptr, i64, i64, ptr)\n";
    m_out << "declare i64 @sph_fmt_append_byte(ptr, i64, i64, i8)\n";
    m_out << "declare i64 @sph_fmt_append_i32(ptr, i64, i64, i32)\n";
    m_out << "declare i64 @sph_fmt_append_i64(ptr, i64, i64, i64)\n";
    m_out << "declare i64 @sph_fmt_append_f64(ptr, i64, i64, double)\n";
    m_out << "declare i64 @sph_fmt_append_bool(ptr, i64, i64, i32)\n";
    m_out << "declare void @sph_println_f32x4(ptr)\n";
    m_out << "declare void @sph_println_i32x4(ptr)\n";
    m_out << "declare void @sph_println_f64x2(ptr)\n";
    m_out << "declare void @sph_println_i64x2(ptr)\n";
    m_out << "declare void @sph_simd_f32x4_construct(ptr, float, float, float, float)\n";
    m_out << "declare void @sph_simd_f32x4_splat(ptr, float)\n";
    m_out << "declare void @sph_simd_f32x4_zero(ptr)\n";
    m_out << "declare void @sph_simd_f32x4_load(ptr, ptr)\n";
    m_out << "declare void @sph_simd_f32x4_store(ptr, ptr)\n";
    m_out << "declare float @sph_simd_f32x4_get(ptr, i32)\n";
    m_out << "declare void @sph_simd_f32x4_set(ptr, i32, float)\n";
    m_out << "declare void @sph_simd_f32x4_add(ptr, ptr, ptr)\n";
    m_out << "declare void @sph_simd_f32x4_sub(ptr, ptr, ptr)\n";
    m_out << "declare void @sph_simd_f32x4_mul(ptr, ptr, ptr)\n";
    m_out << "declare void @sph_simd_f32x4_div(ptr, ptr, ptr)\n";
    m_out << "declare void @sph_simd_f32x4_sqrt(ptr, ptr)\n";
    m_out << "declare void @sph_simd_f32x4_abs(ptr, ptr)\n";
    m_out << "declare void @sph_simd_f32x4_min(ptr, ptr, ptr)\n";
    m_out << "declare void @sph_simd_f32x4_max(ptr, ptr, ptr)\n";
    m_out << "declare float @sph_simd_f32x4_dot(ptr, ptr)\n";
    m_out << "declare float @sph_simd_f32x4_sum(ptr)\n";
    m_out << "declare ptr @sph_simd_f32x4_to_string(ptr)\n";
    m_out << "declare void @sph_simd_i32x4_construct(ptr, i32, i32, i32, i32)\n";
    m_out << "declare void @sph_simd_i32x4_splat(ptr, i32)\n";
    m_out << "declare void @sph_simd_i32x4_zero(ptr)\n";
    m_out << "declare void @sph_simd_i32x4_load(ptr, ptr)\n";
    m_out << "declare void @sph_simd_i32x4_store(ptr, ptr)\n";
    m_out << "declare i32 @sph_simd_i32x4_get(ptr, i32)\n";
    m_out << "declare void @sph_simd_i32x4_set(ptr, i32, i32)\n";
    m_out << "declare void @sph_simd_i32x4_add(ptr, ptr, ptr)\n";
    m_out << "declare void @sph_simd_i32x4_sub(ptr, ptr, ptr)\n";
    m_out << "declare void @sph_simd_i32x4_mul(ptr, ptr, ptr)\n";
    m_out << "declare void @sph_simd_i32x4_div(ptr, ptr, ptr)\n";
    m_out << "declare void @sph_simd_i32x4_abs(ptr, ptr)\n";
    m_out << "declare void @sph_simd_i32x4_min(ptr, ptr, ptr)\n";
    m_out << "declare void @sph_simd_i32x4_max(ptr, ptr, ptr)\n";
    m_out << "declare i32 @sph_simd_i32x4_dot(ptr, ptr)\n";
    m_out << "declare i32 @sph_simd_i32x4_sum(ptr)\n";
    m_out << "declare ptr @sph_simd_i32x4_to_string(ptr)\n";
    m_out << "declare void @sph_simd_f64x2_construct(ptr, double, double)\n";
    m_out << "declare void @sph_simd_f64x2_splat(ptr, double)\n";
    m_out << "declare void @sph_simd_f64x2_zero(ptr)\n";
    m_out << "declare void @sph_simd_f64x2_load(ptr, ptr)\n";
    m_out << "declare void @sph_simd_f64x2_store(ptr, ptr)\n";
    m_out << "declare double @sph_simd_f64x2_get(ptr, i32)\n";
    m_out << "declare void @sph_simd_f64x2_set(ptr, i32, double)\n";
    m_out << "declare void @sph_simd_f64x2_add(ptr, ptr, ptr)\n";
    m_out << "declare void @sph_simd_f64x2_sub(ptr, ptr, ptr)\n";
    m_out << "declare void @sph_simd_f64x2_mul(ptr, ptr, ptr)\n";
    m_out << "declare void @sph_simd_f64x2_div(ptr, ptr, ptr)\n";
    m_out << "declare void @sph_simd_f64x2_sqrt(ptr, ptr)\n";
    m_out << "declare void @sph_simd_f64x2_abs(ptr, ptr)\n";
    m_out << "declare void @sph_simd_f64x2_min(ptr, ptr, ptr)\n";
    m_out << "declare void @sph_simd_f64x2_max(ptr, ptr, ptr)\n";
    m_out << "declare double @sph_simd_f64x2_dot(ptr, ptr)\n";
    m_out << "declare double @sph_simd_f64x2_sum(ptr)\n";
    m_out << "declare ptr @sph_simd_f64x2_to_string(ptr)\n";
    m_out << "declare void @sph_simd_i64x2_construct(ptr, i64, i64)\n";
    m_out << "declare void @sph_simd_i64x2_splat(ptr, i64)\n";
    m_out << "declare void @sph_simd_i64x2_zero(ptr)\n";
    m_out << "declare void @sph_simd_i64x2_load(ptr, ptr)\n";
    m_out << "declare void @sph_simd_i64x2_store(ptr, ptr)\n";
    m_out << "declare i64 @sph_simd_i64x2_get(ptr, i32)\n";
    m_out << "declare void @sph_simd_i64x2_set(ptr, i32, i64)\n";
    m_out << "declare void @sph_simd_i64x2_add(ptr, ptr, ptr)\n";
    m_out << "declare void @sph_simd_i64x2_sub(ptr, ptr, ptr)\n";
    m_out << "declare void @sph_simd_i64x2_mul(ptr, ptr, ptr)\n";
    m_out << "declare void @sph_simd_i64x2_div(ptr, ptr, ptr)\n";
    m_out << "declare void @sph_simd_i64x2_abs(ptr, ptr)\n";
    m_out << "declare void @sph_simd_i64x2_min(ptr, ptr, ptr)\n";
    m_out << "declare void @sph_simd_i64x2_max(ptr, ptr, ptr)\n";
    m_out << "declare i64 @sph_simd_i64x2_dot(ptr, ptr)\n";
    m_out << "declare i64 @sph_simd_i64x2_sum(ptr)\n";
    m_out << "declare ptr @sph_simd_i64x2_to_string(ptr)\n";
    m_out << "declare ptr @sph_alloc(i64)\n";
    m_out << "declare void @sph_free(ptr)\n";
    m_out << "declare void @sph_runtime_configure_limits(i64, i64)\n";
    m_out << "declare void @sph_set_memory_limit(i64)\n";
    m_out << "declare i64 @sph_get_memory_limit()\n";
    m_out << "declare void @sph_mem_dump_leaks()\n";
    m_out << "declare i32 @sph_mem_validate_ptr(ptr)\n";
    m_out << "declare ptr @sph_rc_alloc(i64)\n";
    m_out << "declare void @sph_rc_retain(ptr)\n";
    m_out << "declare void @sph_rc_release(ptr)\n";
    m_out << "declare i64 @sph_rc_count(ptr)\n";
    m_out << "declare ptr @sph_arc_alloc(i64)\n";
    m_out << "declare void @sph_arc_retain(ptr)\n";
    m_out << "declare void @sph_arc_release(ptr)\n";
    m_out << "declare i64 @sph_arc_count(ptr)\n";
    m_out << "declare ptr @sph_file_read(ptr)\n";
    m_out << "declare i32 @sph_file_write(ptr, ptr)\n";
    m_out << "declare i32 @sph_file_append(ptr, ptr)\n";
    m_out << "declare i32 @sph_file_exists(ptr)\n";
    m_out << "declare i32 @sph_file_delete(ptr)\n";
    m_out << "declare void @sph_process_exit(i32)\n";
    m_out << "declare ptr @sph_env_get(ptr)\n";
    m_out << "declare i32 @sph_env_set(ptr, ptr)\n";
    m_out << "declare i64 @sph_string_len(ptr)\n";
    m_out << "declare ptr @sph_string_concat(ptr, ptr)\n";
    m_out << "declare ptr @sph_string_append(ptr, ptr)\n";
    m_out << "declare i32 @sph_string_eq(ptr, ptr)\n";
    m_out << "declare ptr @sph_string_slice(ptr, i64, i64)\n";
    m_out << "declare ptr @sph_vec_create(i64, i64)\n";
    m_out << "declare void @sph_vec_push(ptr, ptr)\n";
    m_out << "declare void @sph_vec_pop(ptr, ptr)\n";
    m_out << "declare ptr @sph_vec_get(ptr, i64)\n";
    m_out << "declare void @sph_vec_set(ptr, i64, ptr)\n";
    m_out << "declare i64 @sph_vec_len(ptr)\n";
    m_out << "declare i64 @sph_vec_cap(ptr)\n";
    m_out << "declare void @sph_vec_destroy(ptr)\n";
    m_out << "declare void @sph_panic(ptr)\n";
    m_out << "declare void @sph_print_backtrace()\n";
    m_out << "declare void @sph_trap_bounds(ptr, i32, i64, i64)\n";
    m_out << "declare void @sph_trap_null(ptr, i32)\n";
    m_out << "declare void @sph_install_crash_handler()\n";
    m_out << "declare i32 @sph_test_exec(ptr, ptr, i32)\n";
    m_out << "declare ptr @sph_test_last_panic()\n";
    m_out << "declare void @sph_test_summary(i32, i32, i32, i32)\n";
    m_out << "declare ptr @sph_result_create_ok(i64, ptr)\n";
    m_out << "declare ptr @sph_result_create_err(i64, ptr)\n";
    m_out << "declare i32 @sph_result_is_ok(ptr)\n";
    m_out << "declare i32 @sph_result_is_err(ptr)\n";
    m_out << "declare ptr @sph_result_unwrap(ptr)\n";
    m_out << "declare void @sph_result_destroy(ptr)\n";
    m_out << "declare ptr @sph_value_create_null()\n";
    m_out << "declare ptr @sph_value_create_bool(i32)\n";
    m_out << "declare ptr @sph_value_create_int(i64)\n";
    m_out << "declare ptr @sph_value_create_float(double)\n";
    m_out << "declare ptr @sph_value_create_string(ptr)\n";
    m_out << "declare ptr @sph_value_create_array(ptr)\n";
    m_out << "declare void @sph_value_destroy(ptr)\n";
    m_out << "declare i32 @sph_value_get_type(ptr)\n";
    m_out << "declare i32 @sph_value_to_bool(ptr)\n";
    m_out << "declare i64 @sph_value_to_int(ptr)\n";
    m_out << "declare double @sph_value_to_float(ptr)\n";
    m_out << "declare ptr @sph_value_to_string(ptr)\n";
    m_out << "declare ptr @sph_dynamic_add(ptr, ptr)\n";
    m_out << "declare ptr @sph_dynamic_sub(ptr, ptr)\n";
    m_out << "declare ptr @sph_dynamic_mul(ptr, ptr)\n";
    m_out << "declare ptr @sph_dynamic_div(ptr, ptr)\n";
    m_out << "declare ptr @sph_dynamic_mod(ptr, ptr)\n";
    m_out << "declare ptr @sph_dynamic_concat(ptr, ptr)\n";
    m_out << "declare i32 @sph_dynamic_eq(ptr, ptr)\n";
    m_out << "declare i32 @sph_dynamic_ne(ptr, ptr)\n";
    m_out << "declare i32 @sph_dynamic_lt(ptr, ptr)\n";
    m_out << "declare i32 @sph_dynamic_le(ptr, ptr)\n";
    m_out << "declare i32 @sph_dynamic_gt(ptr, ptr)\n";
    m_out << "declare i32 @sph_dynamic_ge(ptr, ptr)\n";
    m_out << "declare void @sph_echo_value(ptr)\n";
    m_out << "declare void @sph_echo_string(ptr)\n";
    m_out << "declare void @sph_echo_i32(i32)\n";
    m_out << "declare void @sph_echo_i64(i64)\n";
    m_out << "declare void @sph_echo_f64(double)\n";
    m_out << "declare void @sph_echo_bool(i32)\n";
    m_out << "declare void @sph_var_dump(ptr)\n";
    m_out << "declare ptr @sph_value_create_array_empty()\n";
    m_out << "declare ptr @sph_array_create()\n";
    m_out << "declare ptr @sph_array_get(ptr, ptr)\n";
    m_out << "declare void @sph_array_set(ptr, ptr, ptr)\n";
    m_out << "declare void @sph_array_append(ptr, ptr)\n";
    m_out << "declare i64 @sph_array_count(ptr)\n";
    m_out << "declare void @sph_array_destroy(ptr)\n";
    m_out << "declare void @sph_exception_push_frame(ptr)\n";
    m_out << "declare void @sph_exception_pop_frame()\n";
    m_out << "declare void @sph_exception_throw(ptr)\n";
    m_out << "declare ptr @sph_exception_get_current()\n";
    m_out << "declare i32 @sph_setjmp(ptr) #0\n";
    m_out << "declare ptr @sph_pdo_open(ptr, ptr, ptr)\n";
    m_out << "declare void @sph_pdo_close(ptr)\n";
    m_out << "declare i64 @sph_pdo_exec(ptr, ptr)\n";
    m_out << "declare ptr @sph_pdo_query(ptr, ptr)\n";
    m_out << "declare ptr @sph_pdo_prepare(ptr, ptr)\n";
    m_out << "declare i64 @sph_pdo_last_insert_id(ptr)\n";
    m_out << "declare i32 @sph_pdostatement_execute(ptr, ptr)\n";
    m_out << "declare ptr @sph_pdostatement_fetch(ptr, i32)\n";
    m_out << "declare ptr @sph_pdostatement_fetch_all(ptr, i32)\n";
    m_out << "declare i64 @sph_pdostatement_row_count(ptr)\n";
    m_out << "declare i32 @sph_pdostatement_column_count(ptr)\n";
    m_out << "declare void @sph_pdostatement_close(ptr)\n";
    m_out << "declare ptr @sph_curl_init(ptr)\n";
    m_out << "declare i32 @sph_curl_setopt(ptr, i32, ptr)\n";
    m_out << "declare ptr @sph_curl_exec(ptr)\n";
    m_out << "declare ptr @sph_curl_getinfo(ptr, i32)\n";
    m_out << "declare void @sph_curl_close(ptr)\n";
    m_out << "declare ptr @sph_http_get(ptr)\n";
    m_out << "declare i32 @sph_atomic_load_i32(ptr, i32)\n";
    m_out << "declare void @sph_atomic_store_i32(ptr, i32, i32)\n";
    m_out << "declare i32 @sph_atomic_fetch_add_i32(ptr, i32, i32)\n";
    m_out << "declare i32 @sph_atomic_fetch_sub_i32(ptr, i32, i32)\n";
    m_out << "declare i32 @sph_atomic_exchange_i32(ptr, i32, i32)\n";
    m_out << "declare i32 @sph_atomic_compare_exchange_i32(ptr, i32, i32, i32, i32)\n";
    m_out << "declare i64 @sph_atomic_load_i64(ptr, i32)\n";
    m_out << "declare void @sph_atomic_store_i64(ptr, i64, i32)\n";
    m_out << "declare i64 @sph_atomic_fetch_add_i64(ptr, i64, i32)\n";
    m_out << "declare i64 @sph_atomic_fetch_sub_i64(ptr, i64, i32)\n";
    m_out << "declare i64 @sph_atomic_exchange_i64(ptr, i64, i32)\n";
    m_out << "declare i32 @sph_atomic_compare_exchange_i64(ptr, i64, i64, i32, i32)\n";
    m_out << "declare i32 @sph_atomic_load_bool(ptr, i32)\n";
    m_out << "declare void @sph_atomic_store_bool(ptr, i32, i32)\n";
    m_out << "declare i32 @sph_atomic_exchange_bool(ptr, i32, i32)\n";
    m_out << "declare i32 @sph_atomic_compare_exchange_bool(ptr, i32, i32, i32, i32)\n";
    m_out << "declare ptr @sph_thread_spawn(ptr, ptr)\n";
    m_out << "declare void @sph_thread_join(ptr)\n";
    m_out << "declare void @sph_thread_sleep_ms(i32)\n";
    m_out << "declare ptr @sph_promise_create()\n";
    m_out << "declare void @sph_promise_resolve(ptr, ptr)\n";
    m_out << "declare void @sph_promise_reject(ptr, ptr)\n";
    m_out << "declare i32 @sph_promise_is_ready(ptr)\n";
    m_out << "declare ptr @sph_promise_get_value(ptr)\n";
    m_out << "declare ptr @sph_promise_await(ptr)\n";
    m_out << "declare void @sph_event_loop_init()\n";
    m_out << "declare ptr @sph_event_loop_spawn(ptr, ptr)\n";
    m_out << "declare void @sph_event_loop_yield()\n";
    m_out << "declare void @sph_event_loop_run()\n";
    m_out << "declare void @sph_crypto_zero(ptr, i64)\n";
    m_out << "declare ptr @sph_crypto_sha256(ptr)\n";
    m_out << "declare i32 @sph_crypto_timingsafe_eq(ptr, ptr)\n";
    m_out << "declare ptr @sph_crypto_hmac_sha256(ptr, ptr)\n";
    m_out << "declare i32 @sph_crypto_hmac_sha256_verify(ptr, ptr, ptr)\n\n";

    static const std::unordered_set<std::string> kPredeclaredRuntimeSymbols = {
        "sph_println_i32", "sph_println_i64", "sph_println_f32", "sph_println_f64",
        "sph_println_bool", "sph_println_string", "sph_println_str_slice", "sph_echo_str_slice",
        "sph_string_slice_eq", "sph_string_slice_concat", "sph_string_append_len", "sph_string_concat_n",
        "sph_value_create_string_len", "sph_string_buf_init", "sph_string_buf_init_with_cap",
        "sph_string_buf_from_str", "sph_string_buf_push_str", "sph_string_buf_push_byte",
        "sph_string_buf_push_char", "sph_string_buf_push_i32", "sph_string_buf_push_i64",
        "sph_string_buf_push_f64", "sph_string_buf_push_bool", "sph_string_buf_clear",
        "sph_string_buf_clone", "sph_string_buf_drop", "sph_string_buf_cstr",
        "sph_fmt_append_bytes", "sph_fmt_append_cstr", "sph_fmt_append_byte",
        "sph_fmt_append_i32", "sph_fmt_append_i64", "sph_fmt_append_f64", "sph_fmt_append_bool",
        "sph_println_f32x4", "sph_println_i32x4", "sph_println_f64x2", "sph_println_i64x2",
        "sph_simd_f32x4_construct", "sph_simd_f32x4_splat", "sph_simd_f32x4_zero", "sph_simd_f32x4_load",
        "sph_simd_f32x4_store", "sph_simd_f32x4_get", "sph_simd_f32x4_set", "sph_simd_f32x4_add",
        "sph_simd_f32x4_sub", "sph_simd_f32x4_mul", "sph_simd_f32x4_div", "sph_simd_f32x4_sqrt",
        "sph_simd_f32x4_abs", "sph_simd_f32x4_min", "sph_simd_f32x4_max", "sph_simd_f32x4_dot",
        "sph_simd_f32x4_sum", "sph_simd_f32x4_to_string",
        "sph_simd_i32x4_construct", "sph_simd_i32x4_splat", "sph_simd_i32x4_zero", "sph_simd_i32x4_load",
        "sph_simd_i32x4_store", "sph_simd_i32x4_get", "sph_simd_i32x4_set", "sph_simd_i32x4_add",
        "sph_simd_i32x4_sub", "sph_simd_i32x4_mul", "sph_simd_i32x4_div", "sph_simd_i32x4_abs",
        "sph_simd_i32x4_min", "sph_simd_i32x4_max", "sph_simd_i32x4_dot", "sph_simd_i32x4_sum",
        "sph_simd_i32x4_to_string",
        "sph_simd_f64x2_construct", "sph_simd_f64x2_splat", "sph_simd_f64x2_zero", "sph_simd_f64x2_load",
        "sph_simd_f64x2_store", "sph_simd_f64x2_get", "sph_simd_f64x2_set", "sph_simd_f64x2_add",
        "sph_simd_f64x2_sub", "sph_simd_f64x2_mul", "sph_simd_f64x2_div", "sph_simd_f64x2_sqrt",
        "sph_simd_f64x2_abs", "sph_simd_f64x2_min", "sph_simd_f64x2_max", "sph_simd_f64x2_dot",
        "sph_simd_f64x2_sum", "sph_simd_f64x2_to_string",
        "sph_simd_i64x2_construct", "sph_simd_i64x2_splat", "sph_simd_i64x2_zero", "sph_simd_i64x2_load",
        "sph_simd_i64x2_store", "sph_simd_i64x2_get", "sph_simd_i64x2_set", "sph_simd_i64x2_add",
        "sph_simd_i64x2_sub", "sph_simd_i64x2_mul", "sph_simd_i64x2_div", "sph_simd_i64x2_abs",
        "sph_simd_i64x2_min", "sph_simd_i64x2_max", "sph_simd_i64x2_dot", "sph_simd_i64x2_sum",
        "sph_simd_i64x2_to_string",
        "sph_alloc", "sph_free", "sph_runtime_configure_limits", "sph_set_memory_limit",
        "sph_get_memory_limit", "sph_mem_dump_leaks", "sph_mem_validate_ptr",
        "sph_rc_alloc", "sph_rc_retain", "sph_rc_release", "sph_rc_count",
        "sph_arc_alloc", "sph_arc_retain", "sph_arc_release", "sph_arc_count",
        "sph_file_read", "sph_file_write", "sph_file_append", "sph_file_exists", "sph_file_delete",
        "sph_process_exit", "sph_env_get", "sph_env_set", "sph_string_len", "sph_string_concat",
        "sph_string_append", "sph_string_eq", "sph_string_slice",
        "sph_vec_create", "sph_vec_push", "sph_vec_pop", "sph_vec_get", "sph_vec_set",
        "sph_vec_len", "sph_vec_cap", "sph_vec_destroy",
        "sph_panic", "sph_print_backtrace", "sph_trap_bounds", "sph_trap_null",
        "sph_install_crash_handler", "sph_test_exec", "sph_test_last_panic", "sph_test_summary",
        "sph_result_create_ok", "sph_result_create_err", "sph_result_is_ok",
        "sph_result_is_err", "sph_result_unwrap", "sph_result_destroy",
        "sph_value_create_null", "sph_value_create_bool", "sph_value_create_int",
        "sph_value_create_float", "sph_value_create_string", "sph_value_create_array",
        "sph_value_destroy", "sph_value_get_type", "sph_value_to_bool",
        "sph_value_to_int", "sph_value_to_float", "sph_value_to_string",
        "sph_dynamic_add", "sph_dynamic_sub", "sph_dynamic_mul", "sph_dynamic_div",
        "sph_dynamic_mod", "sph_dynamic_concat", "sph_dynamic_eq", "sph_dynamic_ne",
        "sph_dynamic_lt", "sph_dynamic_le", "sph_dynamic_gt", "sph_dynamic_ge",
        "sph_echo_value", "sph_echo_string", "sph_echo_i32", "sph_echo_i64",
        "sph_echo_f64", "sph_echo_bool", "sph_var_dump",
        "sph_value_create_array_empty", "sph_array_create", "sph_array_get",
        "sph_array_set", "sph_array_append", "sph_array_count", "sph_array_destroy",
        "sph_exception_push_frame", "sph_exception_pop_frame", "sph_exception_throw",
        "sph_exception_get_current", "sph_setjmp",
        "sph_pdo_open", "sph_pdo_close", "sph_pdo_exec", "sph_pdo_query",
        "sph_pdo_prepare", "sph_pdo_last_insert_id",
        "sph_pdostatement_execute", "sph_pdostatement_fetch", "sph_pdostatement_fetch_all",
        "sph_pdostatement_row_count", "sph_pdostatement_column_count", "sph_pdostatement_close",
        "sph_curl_init", "sph_curl_setopt", "sph_curl_exec", "sph_curl_getinfo", "sph_curl_close",
        "sph_http_get",
        "sph_atomic_load_i32", "sph_atomic_store_i32", "sph_atomic_fetch_add_i32",
        "sph_atomic_fetch_sub_i32", "sph_atomic_exchange_i32", "sph_atomic_compare_exchange_i32",
        "sph_atomic_load_i64", "sph_atomic_store_i64", "sph_atomic_fetch_add_i64",
        "sph_atomic_fetch_sub_i64", "sph_atomic_exchange_i64", "sph_atomic_compare_exchange_i64",
        "sph_atomic_load_bool", "sph_atomic_store_bool", "sph_atomic_exchange_bool",
        "sph_atomic_compare_exchange_bool",
        "sph_thread_spawn", "sph_thread_join", "sph_thread_sleep_ms",
        "sph_promise_create", "sph_promise_resolve", "sph_promise_reject",
        "sph_promise_is_ready", "sph_promise_get_value", "sph_promise_await",
        "sph_event_loop_init", "sph_event_loop_spawn", "sph_event_loop_yield", "sph_event_loop_run",
        "sph_crypto_zero", "sph_crypto_sha256", "sph_crypto_timingsafe_eq",
        "sph_crypto_hmac_sha256", "sph_crypto_hmac_sha256_verify"
    };

    m_castTmpCounter = 0;
    for (const auto& fn : module.getFunctions()) {
        if (fn->isDeclaration() && kPredeclaredRuntimeSymbols.count(fn->getName()) > 0) {
            continue;
        }
        emitFunction(*fn);
        m_out << "\n";
    }

    m_out << "attributes #0 = { returns_twice }\n\n";

    if (m_debugInfo) {
        m_out << "; Debug metadata\n";
        m_out << "!llvm.dbg.cu = !{!0}\n";
        m_out << "!llvm.module.flags = !{!2, !3}\n";
        m_out << "!llvm.ident = !{!4}\n\n";

        std::string mainFile = "main.sph";
        if (!module.getSourceFiles().empty()) {
            mainFile = module.getSourceFiles().begin()->second;
        }
        for (char& c : mainFile) {
            if (c == '\\') c = '/';
        }

        m_out << "!0 = distinct !DICompileUnit(language: DW_LANG_C99, file: !1, producer: \"sphc " << SPH_VERSION_STRING << "\", isOptimized: false, runtimeVersion: 0, emissionKind: FullDebug)\n";
        m_out << "!1 = !DIFile(filename: \"" << mainFile << "\", directory: \".\")\n";
        m_out << "!2 = !{i32 7, !\"Dwarf Version\", i32 4}\n";
        m_out << "!3 = !{i32 2, !\"Debug Info Version\", i32 3}\n";
        m_out << "!4 = !{!\"sphc " << SPH_VERSION_STRING << "\"}\n";
    }
}

void LLVMEmitter::emitFunction(const IRFunction& fn) {
    if (fn.isDeclaration()) {
        bool isSretDecl = fn.getName().rfind("sph_", 0) != 0 &&
                          fn.getReturnType() && isAggregateType(*fn.getReturnType()) &&
                          getAggregateByteSize(*fn.getReturnType()) > 0;
        if (isSretDecl) {
            m_out << "declare void @" << fn.getName() << "(ptr";
            const auto& params = fn.getParameters();
            for (const auto& p : params) {
                m_out << ", " << mapValueType(*p->getType());
            }
            m_out << ")\n";
            return;
        }
        m_out << "declare " << mapValueType(*fn.getReturnType()) << " @" << fn.getName() << "(";
        const auto& params = fn.getParameters();
        for (size_t i = 0; i < params.size(); ++i) {
            if (i > 0) m_out << ", ";
            m_out << mapValueType(*params[i]->getType());
        }
        m_out << ")\n";
        return;
    }

    m_localNames.clear();
    m_bbNames.clear();

    auto sanitizeIdent = [](const std::string& raw, const char* fallback) {
        std::string s = raw;
        while (!s.empty() && s.front() == '%') s.erase(s.begin());
        for (char& ch : s) {
            unsigned char uch = static_cast<unsigned char>(ch);
            if (!std::isalnum(uch) && ch != '_' && ch != '.') {
                ch = '_';
            }
        }
        if (s.empty()) s = fallback;
        return s;
    };

    {
        std::unordered_set<std::string> usedLocals;
        usedLocals.insert("__sret");
        size_t anonIdx = 0;
        auto assignLocal = [&](const IRValue* v, const char* fallback) {
            if (!v) return;
            if (m_localNames.count(v)) return;
            std::string base = sanitizeIdent(v->getName(), fallback);
            std::string cand = base;
            while (!usedLocals.insert(cand).second) {
                cand = base + ".u" + std::to_string(anonIdx++);
            }
            m_localNames[v] = "%" + cand;
        };
        for (const auto& p : fn.getParameters()) {
            assignLocal(p.get(), "arg");
        }
        for (const auto& bb : fn.getBlocks()) {
            if (!bb) continue;
            for (const auto& inst : bb->getInstructions()) {
                if (!inst) continue;
                bool producesValue = !inst->getName().empty() ||
                                     (inst->getType() && !inst->getType()->isVoid() &&
                                      inst->getOpcode() != IROpcode::Ret &&
                                      inst->getOpcode() != IROpcode::Br &&
                                      inst->getOpcode() != IROpcode::CondBr &&
                                      inst->getOpcode() != IROpcode::Store &&
                                      inst->getOpcode() != IROpcode::RcRetain &&
                                      inst->getOpcode() != IROpcode::RcRelease &&
                                      inst->getOpcode() != IROpcode::ArcRetain &&
                                      inst->getOpcode() != IROpcode::ArcRelease);
                if (producesValue) {
                    assignLocal(inst.get(), "v");
                }
            }
        }

        std::unordered_set<std::string> usedBlocks;
        size_t bbIdx = 0;
        for (const auto& bb : fn.getBlocks()) {
            if (!bb) continue;
            std::string base = sanitizeIdent(bb->getName(), "bb");
            std::string cand = base;
            while (!usedBlocks.insert(cand).second) {
                cand = base + ".b" + std::to_string(bbIdx++);
            }
            m_bbNames[bb.get()] = cand;
        }
    }

    m_currentFnSret = fn.getReturnType() && isAggregateType(*fn.getReturnType()) &&
                      getAggregateByteSize(*fn.getReturnType()) > 0;
    m_currentFnSretSize = m_currentFnSret ? getAggregateByteSize(*fn.getReturnType()) : 0;

    // Collect sret temporary allocas for aggregate-returning calls so loop calls never grow stack
    std::vector<std::string> entryPreallocas;
    for (const auto& bb : fn.getBlocks()) {
        if (!bb) continue;
        for (const auto& inst : bb->getInstructions()) {
            if (!inst || inst->getOpcode() != IROpcode::Call) continue;
            const auto& c = static_cast<const CallInst&>(*inst);
            bool isSretCall = (c.isIndirect() || c.getCallee().rfind("sph_", 0) != 0) &&
                              c.getType() && isAggregateType(*c.getType()) &&
                              getAggregateByteSize(*c.getType()) > 0;
            if (isSretCall) {
                entryPreallocas.push_back(formatValue(c) + " = alloca " + mapType(*c.getType()));
            }
        }
    }

    if (m_currentFnSret) {
        m_out << "define void @" << fn.getName() << "(ptr %__sret";
        const auto& params = fn.getParameters();
        for (const auto& p : params) {
            m_out << ", " << mapValueType(*p->getType()) << " " << formatValue(*p);
        }
        m_out << ") {\n";
    } else {
        m_out << "define " << mapValueType(*fn.getReturnType()) << " @" << fn.getName() << "(";
        const auto& params = fn.getParameters();
        for (size_t i = 0; i < params.size(); ++i) {
            if (i > 0) m_out << ", ";
            m_out << mapValueType(*params[i]->getType()) << " " << formatValue(*params[i]);
        }
        m_out << ") {\n";
    }

    const auto& blocks = fn.getBlocks();
    for (size_t bi = 0; bi < blocks.size(); ++bi) {
        emitBasicBlock(*blocks[bi], (bi == 0) ? &entryPreallocas : nullptr);
    }

    m_out << "}\n";
    m_currentFnSret = false;
    m_currentFnSretSize = 0;
}

void LLVMEmitter::emitBasicBlock(const IRBasicBlock& bb, const std::vector<std::string>* entryPreallocas) {
    m_out << formatBlockName(&bb) << ":\n";
    if (entryPreallocas) {
        for (const auto& line : *entryPreallocas) {
            m_out << "  " << line << "\n";
        }
    }
    for (const auto& inst : bb.getInstructions()) {
        m_out << "  ";
        emitInstruction(*inst);
        if (m_debugInfo && inst->getLocation().isValid()) {
            m_out << " ; !dbg " << inst->getLocation().line << ":" << inst->getLocation().column;
        }
        m_out << "\n";
    }
}

void LLVMEmitter::emitInstruction(const IRInstruction& inst) {
    switch (inst.getOpcode()) {
        case IROpcode::Alloca: {
            const auto& allocaInst = static_cast<const AllocaInst&>(inst);
            m_out << formatValue(allocaInst) << " = alloca " << mapType(*allocaInst.getAllocatedType());
            break;
        }
        case IROpcode::Load: {
            const auto& loadInst = static_cast<const LoadInst&>(inst);
            std::string ptrOp = ensurePtrOperand(*loadInst.getPointer());
            if (loadInst.getType() && isAggregateType(*loadInst.getType()) &&
                getAggregateByteSize(*loadInst.getType()) > 0) {
                m_out << formatValue(loadInst) << " = getelementptr i8, ptr "
                      << ptrOp << ", i32 0";
            } else {
                m_out << formatValue(loadInst) << " = load " << mapValueType(*loadInst.getType())
                      << ", ptr " << ptrOp;
            }
            break;
        }
        case IROpcode::Store: {
            const auto& storeInst = static_cast<const StoreInst&>(inst);
            const auto& valTy = storeInst.getValue()->getType();
            std::shared_ptr<Type> dstElemTy = nullptr;
            if (storeInst.getPointer()->isInstruction()) {
                const auto* ptrInst = static_cast<const IRInstruction*>(storeInst.getPointer().get());
                if (ptrInst->getOpcode() == IROpcode::Alloca) {
                    dstElemTy = static_cast<const AllocaInst*>(ptrInst)->getAllocatedType();
                } else if (ptrInst->getOpcode() == IROpcode::GetFieldPtr ||
                           ptrInst->getOpcode() == IROpcode::GetElementPtr) {
                    dstElemTy = ptrInst->getType();
                }
            }
            if (!dstElemTy && storeInst.getPointer()->getType() && storeInst.getPointer()->getType()->isPointer()) {
                dstElemTy = std::static_pointer_cast<PointerType>(storeInst.getPointer()->getType())->getPointeeType();
            }
            std::string dstPtrOp = ensurePtrOperand(*storeInst.getPointer());
            if (valTy && dstElemTy && isAggregateType(*valTy) && isAggregateType(*dstElemTy)) {
                size_t aggSize = getAggregateByteSize(*valTy);
                if (aggSize > 0) {
                    m_out << "call void @llvm.memcpy.p0.p0.i64(ptr "
                          << dstPtrOp << ", ptr "
                          << formatValue(*storeInst.getValue()) << ", i64 "
                          << aggSize << ", i1 false)";
                    break;
                }
            }
            m_out << "store " << getValueLlvmType(*storeInst.getValue()) << " "
                  << formatValue(*storeInst.getValue()) << ", ptr "
                  << dstPtrOp;
            break;
        }
        case IROpcode::GetFieldPtr: {
            const auto& gfp = static_cast<const GetFieldPtrInst&>(inst);
            std::string basePtrOp = ensurePtrOperand(*gfp.getBasePtr());
            if (gfp.getBasePtr()->getType()->isStruct() || gfp.getBasePtr()->getType()->isClass()) {
                std::string structName = mapType(*gfp.getBasePtr()->getType());
                m_out << formatValue(gfp) << " = getelementptr inbounds " << structName
                      << ", ptr " << basePtrOp << ", i32 0, i32 " << gfp.getFieldIndex();
            } else {
                m_out << formatValue(gfp) << " = getelementptr inbounds i8, ptr "
                      << basePtrOp << ", i64 " << gfp.getByteOffset();
            }
            break;
        }
        case IROpcode::GetElementPtr: {
            const auto& gep = static_cast<const GetElementPtrInst&>(inst);
            std::string basePtrOp = ensurePtrOperand(*gep.getBasePtr());
            std::string elemType = mapType(*gep.getType());
            m_out << formatValue(gep) << " = getelementptr inbounds " << elemType
                  << ", ptr " << basePtrOp << ", "
                  << getValueLlvmType(*gep.getIndex()) << " " << formatValue(*gep.getIndex());
            break;
        }
        case IROpcode::AddressOf: {
            const auto& addrInst = static_cast<const AddressOfInst&>(inst);
            std::string tgtPtrOp = ensurePtrOperand(*addrInst.getTarget());
            m_out << formatValue(addrInst) << " = getelementptr i8, ptr "
                  << tgtPtrOp << ", i32 0";
            break;
        }
        case IROpcode::Phi: {
            const auto& phi = static_cast<const PhiInst&>(inst);
            m_out << formatValue(phi) << " = phi " << mapValueType(*phi.getType()) << " ";
            const auto& incoming = phi.getIncoming();
            for (size_t i = 0; i < incoming.size(); ++i) {
                if (i > 0) m_out << ", ";
                std::string bbName = formatBlockName(incoming[i].first);
                m_out << "[ " << (incoming[i].second ? formatValue(*incoming[i].second) : "0")
                      << ", %" << bbName << " ]";
            }
            break;
        }
        case IROpcode::Add:
        case IROpcode::Sub:
        case IROpcode::Mul:
        case IROpcode::Div:
        case IROpcode::Mod: {
            const auto& binInst = static_cast<const BinaryInst&>(inst);
            std::string opStr;
            if (binInst.getType()->isFloatingPoint()) {
                switch (binInst.getOpcode()) {
                    case IROpcode::Add: opStr = "fadd"; break;
                    case IROpcode::Sub: opStr = "fsub"; break;
                    case IROpcode::Mul: opStr = "fmul"; break;
                    case IROpcode::Div: opStr = "fdiv"; break;
                    case IROpcode::Mod: opStr = "frem"; break;
                    default:            opStr = "fadd"; break;
                }
            } else {
                bool isUnsigned = binInst.getType()->isUnsignedInteger();
                switch (binInst.getOpcode()) {
                    case IROpcode::Add: opStr = "add"; break;
                    case IROpcode::Sub: opStr = "sub"; break;
                    case IROpcode::Mul: opStr = "mul"; break;
                    case IROpcode::Div: opStr = isUnsigned ? "udiv" : "sdiv"; break;
                    case IROpcode::Mod: opStr = isUnsigned ? "urem" : "srem"; break;
                    default:            opStr = "add"; break;
                }
            }
            m_out << formatValue(binInst) << " = " << opStr << " "
                  << mapValueType(*binInst.getLhs()->getType()) << " "
                  << formatValue(*binInst.getLhs()) << ", " << formatValue(*binInst.getRhs());
            break;
        }
        case IROpcode::Equal:
        case IROpcode::NotEqual:
        case IROpcode::Less:
        case IROpcode::LessEqual:
        case IROpcode::Greater:
        case IROpcode::GreaterEqual: {
            const auto& binInst = static_cast<const BinaryInst&>(inst);
            const auto& lhsTy = binInst.getLhs()->getType();
            std::string lhsLlvm = getValueLlvmType(*binInst.getLhs());
            if (lhsTy && lhsTy->isFloatingPoint()) {
                std::string cmpPred;
                switch (binInst.getOpcode()) {
                    case IROpcode::Equal:        cmpPred = "oeq"; break;
                    case IROpcode::NotEqual:     cmpPred = "une"; break;
                    case IROpcode::Less:         cmpPred = "olt"; break;
                    case IROpcode::LessEqual:    cmpPred = "ole"; break;
                    case IROpcode::Greater:      cmpPred = "ogt"; break;
                    case IROpcode::GreaterEqual: cmpPred = "oge"; break;
                    default:                     cmpPred = "oeq"; break;
                }
                m_out << formatValue(binInst) << " = fcmp " << cmpPred << " "
                      << lhsLlvm << " "
                      << formatValue(*binInst.getLhs()) << ", " << formatValue(*binInst.getRhs());
            } else {
                bool isUnsigned = (lhsLlvm == "ptr") || lhsTy->isUnsignedInteger() || lhsTy->isPointer() ||
                                  lhsTy->isBoolean() || lhsTy->isRc() || lhsTy->isArc() ||
                                  lhsTy->isBox() || lhsTy->isDynamic() || lhsTy->isFunction();
                std::string cmpPred;
                switch (binInst.getOpcode()) {
                    case IROpcode::Equal:        cmpPred = "eq"; break;
                    case IROpcode::NotEqual:     cmpPred = "ne"; break;
                    case IROpcode::Less:         cmpPred = isUnsigned ? "ult" : "slt"; break;
                    case IROpcode::LessEqual:    cmpPred = isUnsigned ? "ule" : "sle"; break;
                    case IROpcode::Greater:      cmpPred = isUnsigned ? "ugt" : "sgt"; break;
                    case IROpcode::GreaterEqual: cmpPred = isUnsigned ? "uge" : "sge"; break;
                    default:                     cmpPred = "eq"; break;
                }
                m_out << formatValue(binInst) << " = icmp " << cmpPred << " "
                      << lhsLlvm << " "
                      << formatValue(*binInst.getLhs()) << ", " << formatValue(*binInst.getRhs());
            }
            break;
        }
        case IROpcode::LogicalAnd:
        case IROpcode::LogicalOr: {
            const auto& binInst = static_cast<const BinaryInst&>(inst);
            std::string logOp = (binInst.getOpcode() == IROpcode::LogicalAnd) ? "and" : "or";
            m_out << formatValue(binInst) << " = " << logOp << " i1 "
                  << formatValue(*binInst.getLhs()) << ", " << formatValue(*binInst.getRhs());
            break;
        }
        case IROpcode::BitwiseAnd:
        case IROpcode::BitwiseOr:
        case IROpcode::BitwiseXor:
        case IROpcode::ShiftLeft:
        case IROpcode::ShiftRight: {
            const auto& binInst = static_cast<const BinaryInst&>(inst);
            bool isUnsigned = binInst.getType() && (binInst.getType()->isUnsignedInteger() || binInst.getType()->isBoolean());
            std::string opStr;
            switch (binInst.getOpcode()) {
                case IROpcode::BitwiseAnd: opStr = "and"; break;
                case IROpcode::BitwiseOr:  opStr = "or"; break;
                case IROpcode::BitwiseXor: opStr = "xor"; break;
                case IROpcode::ShiftLeft:  opStr = "shl"; break;
                case IROpcode::ShiftRight: opStr = isUnsigned ? "lshr" : "ashr"; break;
                default: break;
            }
            m_out << formatValue(binInst) << " = " << opStr << " "
                  << mapValueType(*binInst.getLhs()->getType()) << " "
                  << formatValue(*binInst.getLhs()) << ", " << formatValue(*binInst.getRhs());
            break;
        }
        case IROpcode::Negate: {
            const auto& unInst = static_cast<const UnaryInst&>(inst);
            if (unInst.getType()->isFloatingPoint()) {
                m_out << formatValue(unInst) << " = fneg " << mapValueType(*unInst.getType()) << " "
                      << formatValue(*unInst.getOperand());
            } else {
                m_out << formatValue(unInst) << " = sub " << mapValueType(*unInst.getType()) << " 0, "
                      << formatValue(*unInst.getOperand());
            }
            break;
        }
        case IROpcode::LogicalNot: {
            const auto& unInst = static_cast<const UnaryInst&>(inst);
            m_out << formatValue(unInst) << " = xor i1 " << formatValue(*unInst.getOperand()) << ", 1";
            break;
        }
        case IROpcode::BitwiseNot: {
            const auto& unInst = static_cast<const UnaryInst&>(inst);
            m_out << formatValue(unInst) << " = xor " << mapValueType(*unInst.getType()) << " "
                  << formatValue(*unInst.getOperand()) << ", -1";
            break;
        }
        case IROpcode::Cast: {
            const auto& castInst = static_cast<const CastInst&>(inst);
            auto srcType = castInst.getOperand()->getType();
            auto dstType = castInst.getType();
            std::string srcLlvm = getValueLlvmType(*castInst.getOperand());
            std::string dstLlvm = mapValueType(*dstType);
            std::string srcVal = formatValue(*castInst.getOperand());
            std::string dstVal = formatValue(castInst);

            if (srcLlvm == "ptr" && dstLlvm == "ptr") {
                m_out << dstVal << " = getelementptr i8, ptr " << srcVal << ", i32 0";
                break;
            }
            if (dstType->isBoolean()) {
                if (srcType->isBoolean()) {
                    m_out << dstVal << " = xor i1 " << srcVal << ", false";
                } else if (srcLlvm == "ptr") {
                    m_out << dstVal << " = icmp ne ptr " << srcVal << ", null";
                } else if (srcType->isFloatingPoint()) {
                    m_out << dstVal << " = fcmp une " << srcLlvm << " " << srcVal << ", 0.0";
                } else {
                    m_out << dstVal << " = icmp ne " << srcLlvm << " " << srcVal << ", 0";
                }
                break;
            }
            if (srcType->isBoolean() && dstType->isInteger()) {
                m_out << dstVal << " = zext i1 " << srcVal << " to " << dstLlvm;
                break;
            }
            if (srcType->isBoolean() && dstType->isFloatingPoint()) {
                m_out << dstVal << " = uitofp i1 " << srcVal << " to " << dstLlvm;
                break;
            }

            std::string castOp = "bitcast";
            if (srcLlvm == "ptr" && dstType->isInteger()) {
                castOp = "ptrtoint";
            } else if (srcType->isInteger() && dstLlvm == "ptr") {
                castOp = "inttoptr";
            } else if (srcType->isInteger() && dstType->isInteger()) {
                if (srcType->getSize() < dstType->getSize()) {
                    castOp = srcType->isUnsignedInteger() ? "zext" : "sext";
                } else if (srcType->getSize() > dstType->getSize()) {
                    castOp = "trunc";
                } else {
                    castOp = "bitcast";
                }
            } else if (srcType->isFloatingPoint() && dstType->isInteger()) {
                castOp = dstType->isUnsignedInteger() ? "fptoui" : "fptosi";
            } else if (srcType->isInteger() && dstType->isFloatingPoint()) {
                castOp = srcType->isUnsignedInteger() ? "uitofp" : "sitofp";
            } else if (srcType->isFloatingPoint() && dstType->isFloatingPoint()) {
                if (srcType->getSize() < dstType->getSize()) castOp = "fpext";
                else if (srcType->getSize() > dstType->getSize()) castOp = "fptrunc";
                else castOp = "bitcast";
            }

            m_out << dstVal << " = " << castOp << " "
                  << srcLlvm << " " << srcVal << " to " << dstLlvm;
            break;
        }
        case IROpcode::Ret: {
            const auto& retInst = static_cast<const RetInst&>(inst);
            if (m_currentFnSret && retInst.hasValue()) {
                m_out << "call void @llvm.memcpy.p0.p0.i64(ptr %__sret, ptr "
                      << formatValue(*retInst.getValue()) << ", i64 "
                      << m_currentFnSretSize << ", i1 false)\n  ret void";
            } else if (retInst.hasValue()) {
                m_out << "ret " << mapValueType(*retInst.getValue()->getType()) << " "
                      << formatValue(*retInst.getValue());
            } else {
                m_out << "ret void";
            }
            break;
        }
        case IROpcode::Br: {
            const auto& brInst = static_cast<const BranchInst&>(inst);
            m_out << "br label %" << formatBlockName(brInst.getTarget());
            break;
        }
        case IROpcode::CondBr: {
            const auto& condBr = static_cast<const CondBranchInst&>(inst);
            m_out << "br i1 " << formatValue(*condBr.getCondition())
                  << ", label %" << formatBlockName(condBr.getTrueTarget())
                  << ", label %" << formatBlockName(condBr.getFalseTarget());
            break;
        }
        case IROpcode::Call: {
            const auto& callInst = static_cast<const CallInst&>(inst);
            bool isSretCall = (callInst.isIndirect() || callInst.getCallee().rfind("sph_", 0) != 0) &&
                              callInst.getType() && isAggregateType(*callInst.getType()) &&
                              getAggregateByteSize(*callInst.getType()) > 0;

            if (callInst.isIndirect()) {
                std::string calleePtr = ensurePtrOperand(*callInst.getCalleeValue());
                if (!isSretCall && !callInst.getType()->isVoid()) {
                    m_out << formatValue(callInst) << " = ";
                }
                m_out << "call " << (isSretCall ? std::string("void") : mapValueType(*callInst.getType()))
                      << " " << calleePtr << "(";
            } else {
                if (!isSretCall && !callInst.getType()->isVoid()) {
                    m_out << formatValue(callInst) << " = ";
                }
                std::string calleeName = callInst.getCallee();

                // Map builtin var_dump to runtime function
                if (calleeName == "var_dump") {
                    calleeName = "sph_var_dump";
                }

                // Map builtin println to runtime function
                if (calleeName == "println" && !callInst.getArgs().empty()) {
                    auto argType = callInst.getArgs()[0]->getType();
                    if (argType->isF32x4()) calleeName = "sph_println_f32x4";
                    else if (argType->isI32x4()) calleeName = "sph_println_i32x4";
                    else if (argType->isF64x2()) calleeName = "sph_println_f64x2";
                    else if (argType->isI64x2()) calleeName = "sph_println_i64x2";
                    else if (argType->isI64() || argType->isU64() || argType->isUsize()) calleeName = "sph_println_i64";
                    else if (argType->isF32()) calleeName = "sph_println_f32";
                    else if (argType->isFloatingPoint()) calleeName = "sph_println_f64";
                    else if (argType->isBoolean()) calleeName = "sph_println_bool";
                    else if (argType->isString()) calleeName = "sph_println_string";
                    else calleeName = "sph_println_i32";
                }

                m_out << "call " << (isSretCall ? std::string("void") : mapValueType(*callInst.getType()))
                      << " @" << calleeName << "(";
            }

            bool needComma = false;
            if (isSretCall) {
                m_out << "ptr " << formatValue(callInst);
                needComma = true;
            }
            const auto& args = callInst.getArgs();
            for (size_t i = 0; i < args.size(); ++i) {
                if (needComma || i > 0) m_out << ", ";
                needComma = true;
                std::string argTy = getValueLlvmType(*args[i]);
                m_out << argTy << " " << formatValue(*args[i]);
            }
            m_out << ")";
            break;
        }
        case IROpcode::RcAlloc: {
            const auto& rcAlloc = static_cast<const RcAllocInst&>(inst);
            m_out << formatValue(rcAlloc) << " = call ptr @sph_rc_alloc(i64 " << rcAlloc.getAllocSize() << ")";
            break;
        }
        case IROpcode::RcRetain: {
            const auto& rcRetain = static_cast<const RcRetainInst&>(inst);
            m_out << "call void @sph_rc_retain(ptr " << formatValue(*rcRetain.getPtr()) << ")";
            break;
        }
        case IROpcode::RcRelease: {
            const auto& rcRelease = static_cast<const RcReleaseInst&>(inst);
            m_out << "call void @sph_rc_release(ptr " << formatValue(*rcRelease.getPtr()) << ")";
            break;
        }
        case IROpcode::ArcAlloc: {
            const auto& arcAlloc = static_cast<const ArcAllocInst&>(inst);
            m_out << formatValue(arcAlloc) << " = call ptr @sph_arc_alloc(i64 " << arcAlloc.getAllocSize() << ")";
            break;
        }
        case IROpcode::ArcRetain: {
            const auto& arcRetain = static_cast<const ArcRetainInst&>(inst);
            m_out << "call void @sph_arc_retain(ptr " << formatValue(*arcRetain.getPtr()) << ")";
            break;
        }
        case IROpcode::ArcRelease: {
            const auto& arcRelease = static_cast<const ArcReleaseInst&>(inst);
            m_out << "call void @sph_arc_release(ptr " << formatValue(*arcRelease.getPtr()) << ")";
            break;
        }
        case IROpcode::SetJmp: {
            const auto& sj = static_cast<const SetJmpInst&>(inst);
            m_out << formatValue(sj) << " = call i32 @sph_setjmp(ptr " << formatValue(*sj.getFramePtr()) << ")";
            break;
        }
    }
}

} // namespace sph

