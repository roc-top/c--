#include "GlobalData.h"

#include "../../ir/Module.h"
#include "../../ir/Type.h"
#include "../../ir/Value.h"

#include <cstring>

namespace backend {

namespace {

class Serializer {
public:
    Serializer(const cminus::ir::DataLayout& layout, std::vector<uint8_t>& bytes,
               std::vector<MCRelocation>& relocs, std::string& error)
        : layout_(layout), bytes_(bytes), relocs_(relocs), error_(error) {}

    bool failed() const { return failed_; }

    bool emit(const cminus::ir::Constant* c, const cminus::ir::Type* t) {
        using namespace cminus::ir;
        if (failed_) return false;

        const uint64_t size = layout_.allocSizeBytes(t);
        if (size > INT32_MAX || (t && t->isInt() && t->bits() > 64)) {
            error_ = "全局变量初始化器的布局或整数位宽超出原生后端范围";
            return false;
        }
        const size_t start = bytes_.size();
        if (!c) {
            zeroPad(size);
            return true;
        }

        if (auto* ci = dynamic_cast<const ConstantInt*>(c)) {
            writeLE(ci->value(), (t->bits() + 7) / 8);
            bytes_.resize(start + size, 0);
            return true;
        }
        if (auto* cf = dynamic_cast<const ConstantFP*>(c)) {
            writeLE(cf->bits(), (t->bits() + 7) / 8);
            bytes_.resize(start + size, 0);
            return true;
        }
        if (dynamic_cast<const ConstantPointerNull*>(c)) {
            zeroPad(size ? size : 8);
            return true;
        }
        if (dynamic_cast<const UndefValue*>(c) || dynamic_cast<const PoisonValue*>(c) ||
            dynamic_cast<const ConstantAggregateZero*>(c)) {
            zeroPad(size);
            return true;
        }
        // 符号地址（全局变量或函数）：8 字节指针 + 重定位。
        if (auto* gv = dynamic_cast<const GlobalValue*>(c)) {
            MCRelocation reloc;
            reloc.offset = static_cast<uint32_t>(bytes_.size());
            reloc.symbol = gv->name();
            reloc.pcRelative = false;
            reloc.addend = 0;
            reloc.length = 3;   // 8 字节
            reloc.type = 0;     // UNSIGNED
            relocs_.push_back(reloc);
            zeroPad(8);
            return true;
        }
        if (auto* agg = dynamic_cast<const ConstantAggregate*>(c)) {
            if (t && t->isArray()) {
                const size_t base = bytes_.size();
                for (const Constant* elem : agg->elements()) {
                    if (!emit(elem, t->element())) return false;
                }
                // 元素个数与类型长度不一致时补齐到类型大小。
                const size_t rel = bytes_.size() - base;
                if (rel < size) zeroPad(static_cast<unsigned>(size - rel));
                return true;
            }
            if (t && t->isStruct()) {
                const size_t base = bytes_.size();
                const auto& fields = t->fields();
                for (size_t i = 0; i < agg->elements().size(); ++i) {
                    if (i >= fields.size()) {
                        error_ = "全局结构体初始化器字段过多";
                        return false;
                    }
                    const Type* fieldTy = fields[i];
                    const size_t alignment = t->isPacked() ? 1 : layout_.abiAlign(fieldTy);
                    const size_t relative = bytes_.size() - base;
                    const size_t padding = (alignment - relative % alignment) % alignment;
                    zeroPad(static_cast<unsigned>(padding));
                    if (!emit(agg->elements()[i], fieldTy)) return false;
                }
                const size_t rel = bytes_.size() - base;
                if (rel < size) zeroPad(static_cast<unsigned>(size - rel));
                return true;
            }
        }

        error_ = "全局变量初始化器暂不支持这种常量";
        failed_ = true;
        return false;
    }

private:
    void writeLE(uint64_t v, unsigned size) {
        for (unsigned i = 0; i < size; ++i) {
            bytes_.push_back(static_cast<uint8_t>((v >> (8 * i)) & 0xFF));
        }
    }

    void zeroPad(unsigned n) { bytes_.insert(bytes_.end(), n, 0); }

    const cminus::ir::DataLayout& layout_;
    std::vector<uint8_t>& bytes_;
    std::vector<MCRelocation>& relocs_;
    std::string& error_;
    bool failed_ = false;
};

} // namespace

bool serializeGlobalData(const cminus::ir::Module& module,
                         const cminus::ir::GlobalVariable& global,
                         MCGlobal& data, std::string& error) {
    error.clear();
    data = MCGlobal();
    data.name = global.name();
    data.align = global.align() ? global.align() : module.layout().abiAlign(global.valueType());
    if (data.align == 0) data.align = 1;
    data.readOnly = global.isReadOnlyGlobal();
    Serializer serializer(module.layout(), data.bytes, data.relocations, error);
    if (!serializer.emit(global.initializer(), global.valueType())) return false;
    // 含符号地址（指针）的初始化器不能放进 __TEXT,__const：Mach-O 64 位禁止
    // 文本段里的绝对重定位（ld 报 illegal text-relocation）。这类常量改放
    // __DATA,__data —— 生成代码从不写它们，可写只是段属性。字符串字面量
    // （纯字节数组）没有重定位，仍然是只读的。
    if (!data.relocations.empty()) data.readOnly = false;
    return true;
}

bool collectGlobalData(const cminus::ir::Module& module,
                       std::vector<MCGlobal>& out, std::string& error) {
    out.clear();
    error.clear();
    for (const auto& global : module.globals()) {
        MCGlobal data;
        if (!serializeGlobalData(module, *global, data, error)) return false;
        out.push_back(std::move(data));
    }
    return true;
}

} // namespace backend
