// Value.cpp：使用链维护、RAUW 与常量打印。
#include "Value.h"
#include "Module.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace cminus {
namespace ir {

Use::~Use() {
    // 摘链后置空：重复析构同一条边（例如所有权标记写错）不会再动一次链表。
    if (value_) {
        value_->removeUse(this);
        value_ = nullptr;
    }
}

// 析构时解除所有使用者对自己的引用：把使用者对应操作数槽位置空，
// 使用边从链上摘除。否则删除仍被引用的定义会留下悬垂的 Use::value_。
Value::~Value() {
    while (Use* u = firstUse_) {
        firstUse_ = u->next_;
        if (firstUse_) firstUse_->prev_ = nullptr;
        u->prev_ = u->next_ = nullptr;
        // 操作数槽位就是这条 Use 本身，置空后 user->operand(i) 读到 nullptr。
        u->value_ = nullptr;
    }
}

User::~User() {
    if (!operands_) return;
    // 自持的操作数区交给 delete[] 逐个析构，不能再手动析构一遍：
    // ~Use 会把这条边从被引用值的使用链上摘掉，摘两次会破坏链表。
    if (ownsOperands()) {
        delete[] operands_;
        return;
    }
    // 外部操作数区（Arena）不归本对象所有，只负责解链。
    for (unsigned i = 0, n = rawCount(); i < n; ++i) operands_[i].~Use();
}

void User::dropAllReferences() {
    for (unsigned i = 0, n = rawCount(); i < n; ++i) setOperand(i, nullptr);
}

unsigned Value::numUses() const {
    unsigned n = 0;
    for (const Use* u = firstUse_; u; u = u->next_) ++n;
    return n;
}

void Value::addUse(Use* u) {
    // 头插：常见情况下一个值只有一两个使用者，插到头部最快。
    u->prev_ = nullptr;
    u->next_ = firstUse_;
    if (firstUse_) firstUse_->prev_ = u;
    firstUse_ = u;
}

void Value::removeUse(Use* u) {
    if (u->prev_) u->prev_->next_ = u->next_;
    else firstUse_ = u->next_;
    if (u->next_) u->next_->prev_ = u->prev_;
    u->prev_ = u->next_ = nullptr;
}

void Value::replaceAllUsesWith(Value* other) {
    if (this == other) return;
    // 逐个摘除并改挂到 other 上。边遍历边摘：每轮都从头部取，
    // 这样 removeUse 不会让遍历位置失效。
    while (Use* u = firstUse_) {
        User* user = u->user_;
        // Use 里不再存下标：由所属 User 扫描找到它的位置（操作数很少，够快）。
        user->replaceUse(this, other);
    }
}

void User::replaceUse(Value* from, Value* to) {
    for (unsigned i = 0, n = rawCount(); i < n; ++i) {
        if (operands_[i].value_ == from) setOperand(i, to);
    }
}

void User::setOperand(unsigned i, Value* v) {
    // 定长操作数区：越界写入会踩坏相邻内存，必须在这里拦住。
    // release 构建下也保留判断，代价只有一次比较。
    if (i >= rawCount()) {
#ifndef NDEBUG
        std::fprintf(stderr, "c-- IR: setOperand 越界 i=%u n=%u\n", i, rawCount());
        std::abort();
#endif
        return;
    }
    Use& u = operands_[i];
    if (u.value_ == v) return;
    if (u.value_) u.value_->removeUse(&u);
    u.value_ = v;
    if (v) v->addUse(&u);
}

void User::substituteOperand(Value* from, Value* to) {
    for (unsigned i = 0; i < numOperands(); ++i) {
        if (operands_[i].value_ == from) setOperand(i, to);
    }
}

// 把无符号整数写进任意汇，不产生临时字符串。
template <class S>
static void writeUInt(S& sink, unsigned long long v) {
    char buf[24];
    const char* p = renderUInt(v, buf + sizeof(buf));
    sink.put(p, static_cast<size_t>(buf + sizeof(buf) - p));
}

void Argument::appendTo(Sink& s) const {
    s.put('%');
    if (!name_.empty()) {
        const auto name = formatLocalName(name_);
        s.put(name.data(), name.size());
    } else writeUInt(s, index_);
}

void ConstantInt::appendTo(Sink& s) const {
    if (type() && type()->isInt() && type()->bits() == 1) {
        if (value_) s.put("true", 4); else s.put("false", 5);
        return;
    }
    const int64_t v = signedValue();
    if (v < 0) {
        s.put('-');
        writeUInt(s, static_cast<unsigned long long>(-(v + 1)) + 1ull);
        return;
    }
    writeUInt(s, static_cast<unsigned long long>(v));
}

// LLVM 的十六进制浮点常量统一按 double 位型写 16 位十六进制，
// float 也一样（8 位写法会被解析器拒绝）。写进 18 字节的 buf（"0x" + 16 位）。
void ConstantFP::formatHex(char* buf) const {
    double d;
    if (type() && type()->bits() == 32) {
        float f;
        const uint32_t b = static_cast<uint32_t>(bits_);
        std::memcpy(&f, &b, sizeof(f));
        d = f;   // float 值都能被 double 精确表示，往返无精度损失
    } else {
        std::memcpy(&d, &bits_, sizeof(d));
    }
    uint64_t dbits;
    std::memcpy(&dbits, &d, sizeof(dbits));
    static const char* hex = "0123456789ABCDEF";
    buf[0] = '0';
    buf[1] = 'x';
    for (int i = 0; i < 16; ++i)
        buf[2 + i] = hex[(dbits >> (60 - i * 4)) & 0xF];
}

void ConstantFP::appendTo(Sink& s) const {
    char buf[18];
    formatHex(buf);
    s.put(buf, 18);
}

void ConstantAggregate::appendTo(Sink& s) const {
    const bool braces = type() && (type()->isStruct() || type()->isVar());
    s.put(braces ? '{' : '[');
    for (size_t i = 0; i < elems_.size(); ++i) {
        if (i) s.put(", ", 2);
        const std::string& t = elems_[i]->type()->toString();
        s.put(t.data(), t.size());
        s.put(' ');
        elems_[i]->appendTo(s);
    }
    s.put(braces ? '}' : ']');
}


// ---------------------------------------------------------------------------
// Context 的常量池
// ---------------------------------------------------------------------------

ConstantInt* Context::getInt(Type* t, uint64_t v) {
    // 按类型位宽截断：池子里存的就是该 iN 的位型，打印时不会出现超出类型的值。
    if (t && t->isInt() && t->bits() > 0 && t->bits() < 64)
        v &= (1ull << t->bits()) - 1;
    ConstKey k{t, v};
    auto it = ints_.find(k);
    if (it != ints_.end()) return it->second;
    std::unique_ptr<ConstantInt> owned(new ConstantInt(t, v));
    ConstantInt* c = owned.get();
    ownedConsts_.push_back(std::move(owned));
    ints_.emplace(k, c);
    return c;
}

ConstantFP* Context::getFpBits(Type* t, uint64_t bits) {
    ConstKey k{t, bits};
    auto it = fps_.find(k);
    if (it != fps_.end()) return it->second;
    std::unique_ptr<ConstantFP> owned(new ConstantFP(t, bits));
    ConstantFP* c = owned.get();
    ownedConsts_.push_back(std::move(owned));
    fps_.emplace(k, c);
    return c;
}

ConstantPointerNull* Context::getNull(Type* t) {
    auto it = nulls_.find(t);
    if (it != nulls_.end()) return it->second;
    std::unique_ptr<ConstantPointerNull> owned(new ConstantPointerNull(t));
    ConstantPointerNull* c = owned.get();
    ownedConsts_.push_back(std::move(owned));
    nulls_.emplace(t, c);
    return c;
}

UndefValue* Context::getUndef(Type* t) {
    auto it = undefs_.find(t);
    if (it != undefs_.end()) return it->second;
    std::unique_ptr<UndefValue> owned(new UndefValue(t));
    UndefValue* c = owned.get();
    ownedConsts_.push_back(std::move(owned));
    undefs_.emplace(t, c);
    return c;
}

PoisonValue* Context::getPoison(Type* t) {
    auto it = poisons_.find(t);
    if (it != poisons_.end()) return it->second;
    std::unique_ptr<PoisonValue> owned(new PoisonValue(t));
    PoisonValue* c = owned.get();
    ownedConsts_.push_back(std::move(owned));
    poisons_.emplace(t, c);
    return c;
}

ConstantAggregateZero* Context::getZero(Type* t) {
    auto it = zeros_.find(t);
    if (it != zeros_.end()) return it->second;
    std::unique_ptr<ConstantAggregateZero> owned(new ConstantAggregateZero(t));
    ConstantAggregateZero* c = owned.get();
    ownedConsts_.push_back(std::move(owned));
    zeros_.emplace(t, c);
    return c;
}

ConstantAggregate* Context::getAggregate(Type* t, const std::vector<Constant*>& elems) {
    // 聚合常量不做去重：构造点很少，去重的键比较反而更贵。
    // 但所有权必须交给 Context，否则每次构造都泄漏一份。
    std::unique_ptr<ConstantAggregate> owned(new ConstantAggregate(t, elems));
    ConstantAggregate* c = owned.get();
    ownedConsts_.push_back(std::move(owned));
    return c;
}

} // 结束命名空间 ir
} // 结束命名空间 cminus
