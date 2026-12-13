#ifndef parse_Table_h
#define parse_Table_h

#include "Names.h"
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

// 名字表。
// items 按放入的顺序排，遍历时就是声明顺序。
// slots 是旁边的哈希表，查找时先算哈希再比对指针，不用从头扫到尾。
// 键是驻留后的名字。first 指向那一份字符串，second 是指针。
// get 找不到就返回空，不往表里放东西。put 才放入或替换。
// 空表不分配数组。
template<class T>
class Table {
public:
    struct Item {
        const std::string* first = nullptr;
        T* second = nullptr;
    };

    using iterator = typename std::vector<Item>::iterator;
    using const_iterator = typename std::vector<Item>::const_iterator;

    Table() = default;
    Table(const Table&) = delete;
    Table& operator=(const Table&) = delete;
    Table(Table&& other) noexcept : rep(other.rep) { other.rep = nullptr; }
    Table& operator=(Table&& other) noexcept {
        if (this != &other) {
            delete rep;
            rep = other.rep;
            other.rep = nullptr;
        }
        return *this;
    }
    ~Table() { delete rep; }

    iterator begin() { return bag().begin(); }
    iterator end() { return bag().end(); }
    const_iterator begin() const { return bag().begin(); }
    const_iterator end() const { return bag().end(); }

    bool empty() const { return !rep || rep->items.empty(); }
    std::size_t size() const { return rep ? rep->items.size() : 0; }

    iterator find(const std::string& name) {
        int ix = indexOf(name);
        return ix < 0 ? end() : bag().begin() + ix;
    }
    const_iterator find(const std::string& name) const {
        int ix = indexOf(name);
        return ix < 0 ? end() : bag().begin() + ix;
    }

    // 没有这个名字时返回空，表的内容不变。
    T* get(const std::string& name) const {
        int ix = indexOf(name);
        return ix < 0 ? nullptr : rep->items[static_cast<std::size_t>(ix)].second;
    }
    // key 已经是 internName 的结果时用这一份，省一次驻留。
    T* get(const std::string* key) const {
        int ix = indexOfKey(key);
        return ix < 0 ? nullptr : rep->items[static_cast<std::size_t>(ix)].second;
    }
    // 按字节查找：不构造 std::string，也不驻留。用于热点路径（继承链、成员名）。
    T* get(const char* p, std::size_t n) const {
        if (!rep || rep->slots.empty()) return nullptr;
        const std::size_t mask = rep->slots.size() - 1;
        for (std::size_t i = mix(p, n) & mask;; i = (i + 1) & mask) {
            const int ix = rep->slots[i];
            if (ix < 0) return nullptr;
            const std::string* key = rep->items[static_cast<std::size_t>(ix)].first;
            if (key->size() == n && (n == 0 || std::memcmp(key->data(), p, n) == 0))
                return rep->items[static_cast<std::size_t>(ix)].second;
        }
    }
    bool has(const char* p, std::size_t n) const { return get(p, n) != nullptr; }

    // 已有这个名字就换上新指针，没有就追加一条。
    void put(const std::string& name, T* value) {
        const std::string* key = internName(name);
        int ix = indexOfKey(key);
        if (ix >= 0) {
            rep->items[static_cast<std::size_t>(ix)].second = value;
            return;
        }
        edit().push_back(Item{key, value});
        if (rep->slots.size() < rep->items.size() * 2) rehash();
        else place(static_cast<int>(rep->items.size() - 1));
    }

    std::size_t count(const std::string& name) const {
        return indexOf(name) < 0 ? 0 : 1;
    }

private:
    struct Rep {
        std::vector<Item> items;
        std::vector<int> slots;
    };
    Rep* rep = nullptr;

    static std::vector<Item>& none() {
        static std::vector<Item> empty;
        return empty;
    }
    std::vector<Item>& bag() { return rep ? rep->items : none(); }
    const std::vector<Item>& bag() const { return rep ? rep->items : none(); }
    std::vector<Item>& edit() {
        if (!rep) rep = new Rep;
        return rep->items;
    }

    static std::uint32_t mix(const std::string& name) {
        std::uint32_t h = 2166136261u;
        for (unsigned char c : name) {
            h ^= c;
            h *= 16777619u;
        }
        return h == 0 ? 1 : h;
    }
    static std::uint32_t mix(const char* p, std::size_t n) {
        std::uint32_t h = 2166136261u;
        for (std::size_t i = 0; i < n; ++i) {
            h ^= static_cast<unsigned char>(p[i]);
            h *= 16777619u;
        }
        return h == 0 ? 1 : h;
    }

    int indexOfKey(const std::string* key) const {
        if (!rep || rep->slots.empty()) return -1;
        const std::size_t mask = rep->slots.size() - 1;
        for (std::size_t i = mix(*key) & mask;; i = (i + 1) & mask) {
            int ix = rep->slots[i];
            if (ix < 0) return -1;
            if (rep->items[static_cast<std::size_t>(ix)].first == key) return ix;
        }
    }

    int indexOf(const std::string& name) const {
        return indexOfKey(internName(name));
    }

    void place(int ix) {
        const std::size_t mask = rep->slots.size() - 1;
        const std::string* key = rep->items[static_cast<std::size_t>(ix)].first;
        for (std::size_t i = mix(*key) & mask;; i = (i + 1) & mask) {
            if (rep->slots[i] < 0) {
                rep->slots[i] = ix;
                return;
            }
        }
    }

    void rehash() {
        std::size_t n = 8;
        while (n < rep->items.size() * 2) n *= 2;
        rep->slots.assign(n, -1);
        for (int i = 0; i < static_cast<int>(rep->items.size()); ++i) place(i);
    }
};

#endif
