#include "../src/runtime/Runtime.h"
#include <thread>
#include <cstdlib>
#include <cstring>
using runtime::value::Value;
using runtime::value::Kind;
static void check(bool yes) { if (!yes) std::abort(); }
int main() {
    runtime::Heap heap;
    void* container = nullptr;
    runtime::Heap::Root root(heap,container);
    heap.allocateInto(container,sizeof(Value),[&](void* object,const std::function<void(void*)>& visit) {
        auto value = heap.loadValue(static_cast<Value*>(object));
        if (value.hasReference()) visit(value.reference());
    });
    void* buffer = nullptr;
    {
        runtime::Heap::Root temporary(heap,buffer);
        heap.allocateInto(buffer,64);
        std::memcpy(buffer,"live reference",15);
        heap.storeValue(static_cast<Value*>(container),Value::reference(Kind::Object,buffer));
        buffer = nullptr;
    }
    heap.collect();
    auto live = heap.loadValue(static_cast<Value*>(container));
    check(live.hasReference() && std::memcmp(live.reference(),"live reference",15) == 0);
    heap.storeValue(static_cast<Value*>(container),Value::shortString("inline",6));
    heap.collect();
    auto text = heap.loadValue(static_cast<Value*>(container));
    check(!text.hasReference() && text.shortLength() == 6);
    // Replacing a reference during marking preserves the overwritten target
    // for that cycle, while inline bytes that resemble a pointer stay untraced.
    heap.allocateInto(buffer,64);
    heap.storeValue(static_cast<Value*>(container),Value::reference(Kind::Object,buffer));
    buffer = nullptr;
    heap.begin();
    heap.storeValue(static_cast<Value*>(container),Value::scalar(Kind::U64,UINT64_MAX));
    heap.collect();
    check(heap.objects() == 2);
    heap.collect();
    check(heap.objects() == 1);
    // A reader must never see a string tag paired with the scalar's bits.
    Value shared;
    std::atomic<bool> done{false};
    std::thread writer([&] {
        for (int i=0;i<100000;++i) {
            runtime::value::SlotAccess::publish(&shared,Value::shortString("abcdefghijklmn",14));
            runtime::value::SlotAccess::publish(&shared,Value::scalar(Kind::I64,UINT64_MAX));
        }
        done.store(true,std::memory_order_release);
    });
    do {
        auto value = runtime::value::SlotAccess::load(&shared);
        if (value.kind() == Kind::String) {
            char bytes[14]; value.copyShortString(bytes);
            check(std::memcmp(bytes,"abcdefghijklmn",14) == 0);
        } else if (value.kind() == Kind::I64) check(value.payload == UINT64_MAX);
        else check(value.kind() == Kind::Null);
    } while (!done.load(std::memory_order_acquire));
    writer.join();
    Value global;
    heap.registerValueRoot(&global);
    void* target = heap.allocate(48);
    heap.storeValue(&global,Value::reference(Kind::Object,target));
    heap.collect();
    check(heap.loadValue(&global).reference() == target);
    check(heap.objects() == 2);
    heap.storeValue(&global,Value::shortString("no reference",12));
    heap.collect();
    check(heap.objects() == 1);
    {
        runtime::Heap mappedHeap;
        runtime::Scheduler scheduler(1);
        scheduler.attach(mappedHeap);
        auto task = scheduler.submit([&] {
            return runtime::Scheduler::callGeneratedOnce([&] {
                // Frame VRs run downward: payload, metadata, adjacent raw ref.
                uintptr_t words[3] = {};
                const uint8_t raw = 4, tagged = 2;
                auto* frame = runtime::Scheduler::publishFrameFast(
                    reinterpret_cast<uintptr_t>(words), 3, &raw, &tagged);
                auto first = Value::reference(Kind::Object, mappedHeap.allocate(48));
                words[0] = first.payload; words[1] = first.meta;
                words[2] = reinterpret_cast<uintptr_t>(mappedHeap.allocate(64));
                runtime::Scheduler::systemCall([&] { mappedHeap.collect(); });
                check(mappedHeap.objects() == 2);
                words[1] = Value::scalar(Kind::U64, 0).meta;
                runtime::Scheduler::systemCall([&] { mappedHeap.collect(); });
                check(mappedHeap.objects() == 1);
                words[2] = 0;
                runtime::Scheduler::systemCall([&] { mappedHeap.collect(); });
                check(mappedHeap.objects() == 0);
                runtime::Scheduler::unpublishFrameFast(frame);
            }, 16384);
        });
        scheduler.join(task);
    }

}
