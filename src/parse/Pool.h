#ifndef parse_Pool_h
#define parse_Pool_h

#include <cstddef>
#include <new>
#include <type_traits>
#include <utility>
#include <vector>

// 语法树从这里分配。
// 节点连在几块大内存上，不再每个节点单独向系统要一次。
// 池销毁时按创建的反序调用析构，字符串和数组会释放。
// 子节点也在池里，节点析构函数不要 delete 它们。
class Pool {
    struct Chunk {
        char* data = nullptr;
        std::size_t used = 0;
        std::size_t cap = 0;
    };
    struct Fin {
        void (*fn)(void*) = nullptr;
        void* p = nullptr;
    };

    std::vector<Chunk> chunks;
    std::vector<Fin> fins;

    void grow(std::size_t need) {
        std::size_t cap = 64 * 1024;
        if (!chunks.empty() && chunks.back().cap * 2 > cap) cap = chunks.back().cap * 2;
        if (cap < need) cap = need;
        Chunk chunk;
        chunk.data = new char[cap];
        chunk.cap = cap;
        chunks.push_back(chunk);
    }

    void* alloc(std::size_t size, std::size_t align) {
        if (align < alignof(void*)) align = alignof(void*);
        if (chunks.empty()) grow(size + align);
        std::size_t used = chunks.back().used;
        std::size_t aligned = (used + align - 1) & ~(align - 1);
        if (aligned + size > chunks.back().cap) {
            grow(size + align);
            used = 0;
            aligned = 0;
        }
        chunks.back().used = aligned + size;
        return chunks.back().data + aligned;
    }

public:
    Pool() = default;
    Pool(const Pool&) = delete;
    Pool& operator=(const Pool&) = delete;

    ~Pool() {
        for (std::size_t i = fins.size(); i > 0; --i) fins[i - 1].fn(fins[i - 1].p);
        for (Chunk& chunk : chunks) delete[] chunk.data;
    }

    template<class T, class... Args>
    T* make(Args&&... args) {
        return makeExtra<T>(0, std::forward<Args>(args)...);
    }

    // 节点后面再留 extra 字节，用来按实参个数、语句条数排指针。
    // 个数在构造时已经知道，不再另开一个会扩容的数组。
    template<class T, class... Args>
    T* makeExtra(std::size_t extra, Args&&... args) {
        void* mem = alloc(sizeof(T) + extra, alignof(T));
        T* obj = new (mem) T(std::forward<Args>(args)...);
        // 只有带字符串或数组的节点才登记析构。字面量、变量、运算这些热节点整块释放。
        if (!std::is_trivially_destructible<T>::value) {
            fins.push_back(Fin{[](void* p) { static_cast<T*>(p)->~T(); }, obj});
        }
        return obj;
    }

    // 按个数分配一组 T，不调用构造。用来排语句指针和形参，用完跟池一起释放。
    template<class T>
    T* array(std::size_t n) {
        if (!n) return nullptr;
        return static_cast<T*>(alloc(sizeof(T) * n, alignof(T)));
    }
};

#endif
