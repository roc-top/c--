// Type.cpp：类型唯一化、类型打印与数据布局常量。
#include "Type.h"
// Context 持有常量（unique_ptr<Constant>），析构需要完整的 Constant 定义。
#include "Value.h"
#include "Module.h"

#include <algorithm>
#include <sstream>

namespace cminus {
namespace ir {
namespace {

// ABI 对齐（字节）。与 LLVM 在 x86_64 / aarch64 上的默认值一致。
unsigned naturalAlign(unsigned bits) {
    if (bits <= 8) return 1;
    if (bits <= 16) return 2;
    if (bits <= 32) return 4;
    if (bits <= 64) return 8;
    // LLVM ABI 对齐要求；此处只用于 i128 等宽整数。
    return 16;
}

} // 结束匿名命名空间

const std::string& Type::toString() const {
    if (textCache_.empty()) textCache_ = buildText();
    return textCache_;
}

std::string Type::buildText() const {
    switch (kind_) {
        case TypeKind::Void:
            return "void";
        case TypeKind::Int:
            return "i" + std::to_string(bits_);
        case TypeKind::Float:
            return bits_ == 32 ? "float" : "double";
        case TypeKind::Ptr:
            // opaque pointer：不打印 pointee。
            return addrSpace_ == 0 ? "ptr" : "ptr addrspace(" + std::to_string(addrSpace_) + ")";
        case TypeKind::Array:
            return "[" + std::to_string(count_) + " x " + elem_->toString() + "]";
        case TypeKind::Vector:
            return "<" + std::to_string(count_) + " x " + elem_->toString() + ">";
        case TypeKind::Struct: {
            if (!name_.empty()) return "%" + formatLocalName(name_);
            return structBody();
        }
        case TypeKind::Function: {
            std::string s = ret_->toString() + " (";
            for (size_t i = 0; i < params_.size(); ++i) {
                if (i) s += ", ";
                s += params_[i]->toString();
            }
            return s + ")";
        }
        case TypeKind::Var:
            // 打印成具体的结构体，产物仍是合法 LLVM IR。
            return "{ i64, i64 }";
    }
    return "<invalid>";
}

const std::string& Type::structBody() const {
    if (kind_ != TypeKind::Struct) return toString();
    if (bodyCache_.empty()) {
        std::string s = packed_ ? "<{" : "{";
        for (size_t i = 0; i < fields_.size(); ++i) {
            if (i) s += ", ";
            s += fields_[i]->toString();
        }
        s += packed_ ? "}>" : "}";
        bodyCache_ = std::move(s);
    }
    return bodyCache_;
}

Context::Context() {
    // 常量池在中等规模模块里通常上千条，预置桶数省掉前几次 rehash。
    ints_.reserve(1024);
    fps_.reserve(64);
    table_.reserve(64);
}
Context::~Context() = default;

Type* Context::intern(TypeKind kind, const std::string& key) {
    auto it = table_.find(key);
    if (it != table_.end()) return it->second;
    std::unique_ptr<Type> t(new Type());
    t->kind_ = kind;
    t->key_ = key;
    Type* raw = t.get();
    owned_.push_back(std::move(t));
    table_.emplace(key, raw);
    return raw;
}

Type* Context::voidTy() {
    if (!void_) void_ = intern(TypeKind::Void, "void");
    return void_;
}

Type* Context::intTy(unsigned bits) {
    // 只允许 LLVM 支持的整数位宽，避免打印出 llvm-as 拒绝的 i3 之类。
    if (bits != 1 && bits != 8 && bits != 16 && bits != 32 && bits != 64 && bits != 128) return nullptr;
    if (Type* cached = intCache_[bits]) return cached;
    Type* t = intern(TypeKind::Int, "i" + std::to_string(bits));
    t->bits_ = bits;
    intCache_[bits] = t;
    return t;
}

Type* Context::floatTy(unsigned bits) {
    if (bits != 32 && bits != 64) return nullptr;
    Type*& cached = floatCache_[bits == 32 ? 0 : 1];
    if (cached) return cached;
    Type* t = intern(TypeKind::Float, bits == 32 ? "f32" : "f64");
    t->bits_ = bits;
    cached = t;
    return t;
}

Type* Context::ptrTy(unsigned addrSpace) {
    if (addrSpace < 8 && ptrCache_[addrSpace]) return ptrCache_[addrSpace];
    Type* t = intern(TypeKind::Ptr, "ptr(" + std::to_string(addrSpace) + ")");
    t->addrSpace_ = addrSpace;
    if (addrSpace < 8) ptrCache_[addrSpace] = t;
    return t;
}

Type* Context::arrayTy(Type* elem, uint64_t count) {
    std::string key = "[" + std::to_string(count) + "x" + elem->key() + "]";
    Type* t = intern(TypeKind::Array, key);
    t->elem_ = elem;
    t->count_ = count;
    return t;
}

Type* Context::vectorTy(Type* elem, unsigned count) {
    if (!elem || !elem->isInt() || elem->bits() != 32 || count != 4) return nullptr;
    std::string key = "<" + std::to_string(count) + "x" + elem->key() + ">";
    Type* t = intern(TypeKind::Vector, key);
    t->elem_ = elem;
    t->count_ = count;
    t->bits_ = elem->bits() * count;
    return t;
}

Type* Context::structTy(const std::vector<Type*>& fields, bool packed) {
    std::string key = packed ? "<{" : "{";
    for (size_t i = 0; i < fields.size(); ++i) {
        if (i) key += ",";
        key += fields[i]->key();
    }
    key += packed ? "}>" : "}";
    Type* t = intern(TypeKind::Struct, key);
    t->fields_ = fields;
    t->packed_ = packed;
    return t;
}

Type* Context::namedStructTy(const std::string& name) {
    // 具名结构体按名字唯一化；先建一个 opaque 的占位，再 setStructBody 补全。
    Type* t = intern(TypeKind::Struct, "%" + name);
    if (t->name_.empty()) {
        t->name_ = name;
        t->opaque_ = true;
        named_.push_back(t);
    }
    return t;
}

void Context::setStructBody(Type* ty, const std::vector<Type*>& fields, bool packed) {
    if (!ty || ty->kind_ != TypeKind::Struct || ty->name_.empty()) return;
    ty->fields_ = fields;
    ty->packed_ = packed;
    ty->opaque_ = false;
    ty->textCache_.clear();   // 结构体本体变了，重算打印文本
    ty->bodyCache_.clear();
}

Type* Context::varTy() {
    static const char* kVarKey = "var{i64,i64}";
    auto it = table_.find(kVarKey);
    if (it != table_.end()) return it->second;
    Type* i64 = intTy(64);
    std::unique_ptr<Type> t(new Type());
    t->kind_ = TypeKind::Var;
    t->fields_ = {i64, i64};
    t->key_ = kVarKey;
    Type* raw = t.get();
    owned_.push_back(std::move(t));
    table_.emplace(kVarKey, raw);
    return raw;
}

Type* Context::fnTy(Type* ret, const std::vector<Type*>& params) {
    // 先查缓存：类型已唯一化，指针相等即类型相等，命中路径零分配。
    for (const FnEntry& e : fnEntries_) {
        if (e.ret == ret && e.params == params) return e.fnType;
    }
    std::string key = "fn(" + ret->key() + ")(";
    for (size_t i = 0; i < params.size(); ++i) {
        if (i) key += ",";
        key += params[i]->key();
    }
    key += ")";
    Type* t = intern(TypeKind::Function, key);
    t->ret_ = ret;
    t->params_ = params;
    fnEntries_.push_back(FnEntry{ret, params, t});
    return t;
}

DataLayout DataLayout::x86_64() {
    DataLayout d;
    // 地址空间 1(托管堆) 与 2(语言栈) 保持 64 位指针，供自定义语义使用。
    d.text_ = "e-m:e-p1:64:64-p2:64:64-i64:64-i128:128-n8:16:32:64-S128";
    d.triple_ = "x86_64-unknown-linux-gnu";
    return d;
}

DataLayout DataLayout::aarch64() {
    DataLayout d;
    d.text_ = "e-m:e-p1:64:64-p2:64:64-i8:8:32-i16:16:32-i64:64-i128:128-n32:64-S128";
    d.triple_ = "aarch64-unknown-linux-gnu";
    return d;
}

uint64_t DataLayout::sizeInBits(const Type* t) const {
    if (!t) return 0;
    switch (t->kind()) {
        case TypeKind::Void:
            return 0;
        case TypeKind::Int:
        case TypeKind::Float:
            return t->bits();
        case TypeKind::Ptr:
            return pointerBits(t->addrSpace());
        case TypeKind::Array:
            // 元素间距取 alloc size（sizeInBits 已含补齐），与 LLVM 的 GEP 步进一致。
            return t->count() * sizeInBits(t->element());
        case TypeKind::Vector:
            return t->count() * sizeInBits(t->element());
        case TypeKind::Var:
            return 128;   // { i64, i64 }
        case TypeKind::Struct: {
            if (t->isOpaqueStruct()) return 0;
            uint64_t bits = 0;
            for (Type* f : t->fields()) {
                const uint64_t fa = t->isPacked() ? 1 : abiAlign(f) * 8ull;
                // 每个字段按自身对齐向上取整，然后累加。
                if (fa > 1) bits = (bits + fa - 1) / fa * fa;
                bits += sizeInBits(f);
            }
            // 整体再按结构体对齐补齐到 alloc size，否则后续字段/数组元素会错位。
            const uint64_t sa = t->isPacked() ? 8ull : abiAlign(t) * 8ull;
            if (sa > 8) bits = (bits + sa - 1) / sa * sa;
            return bits;
        }
        case TypeKind::Function:
            return 0;
    }
    return 0;
}

namespace {
uint64_t addBytes(uint64_t a, uint64_t b) {
    return b > UINT64_MAX - a ? UINT64_MAX : a + b;
}

uint64_t alignBytes(uint64_t size, unsigned align) {
    const uint64_t mask = align - 1;
    return size > UINT64_MAX - mask ? UINT64_MAX : (size + mask) & ~mask;
}
}

uint64_t DataLayout::allocSizeBytes(const Type* t) const {
    if (!t) return 0;
    if (t->isArray()) {
        const auto stride = allocSizeBytes(t->element());
        return stride && t->count() > UINT64_MAX / stride ? UINT64_MAX : stride * t->count();
    }
    if (t->isStruct()) return fieldOffsetBytes(t, t->fields().size());
    const uint64_t bits = sizeInBits(t);
    return alignBytes(bits / 8 + (bits % 8 != 0), abiAlign(t));
}

uint64_t DataLayout::fieldOffsetBytes(const Type* structure, size_t index) const {
    uint64_t offset = 0;
    const auto& fields = structure->fields();
    for (size_t i = 0; i < index; ++i) {
        if (!structure->isPacked()) offset = alignBytes(offset, abiAlign(fields[i]));
        offset = addBytes(offset, allocSizeBytes(fields[i]));
    }
    return alignBytes(offset, index < fields.size() && !structure->isPacked()
        ? abiAlign(fields[index]) : abiAlign(structure));
}

unsigned DataLayout::abiAlign(const Type* t) const {
    if (!t) return 1;
    switch (t->kind()) {
        case TypeKind::Void:
            return 1;
        case TypeKind::Int:
        case TypeKind::Float:
            return naturalAlign(t->bits());
        case TypeKind::Ptr:
            return static_cast<unsigned>(pointerBits(t->addrSpace()) / 8);
        case TypeKind::Array:
            return abiAlign(t->element());
        case TypeKind::Vector:
            return 16;
        case TypeKind::Var:
            return 8;
        case TypeKind::Struct: {
            if (t->isPacked()) return 1;
            unsigned a = 1;
            for (Type* f : t->fields()) a = std::max(a, abiAlign(f));
            return a;
        }
        case TypeKind::Function:
            return 1;
    }
    return 1;
}

unsigned DataLayout::pointerBits(unsigned) const {
    // C-- 只在 64 位目标上工作；所有地址空间都是 64 位。
    return 64;
}

} // 结束命名空间 ir
} // 结束命名空间 cminus
