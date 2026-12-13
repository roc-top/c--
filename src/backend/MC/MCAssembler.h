#ifndef cminus_backend_MCAssembler_h
#define cminus_backend_MCAssembler_h

#include "MCInst.h"
#include <ostream>
#include <vector>

namespace backend {

class MCStreamer {
public:
    virtual ~MCStreamer() = default;
    virtual void emitLabel(const std::string& label) = 0;
    virtual void emitInstruction(const MCInst& inst) = 0;
};

// 把编码结果写成文本（每行一串十六进制），用于与外部汇编器的字节对照。
class MCAsmStreamer : public MCStreamer {
public:
    explicit MCAsmStreamer(std::ostream& os) : os_(os) {}
    void emitLabel(const std::string& label) override;
    void emitInstruction(const MCInst& inst) override;

private:
    std::ostream& os_;
};

} // namespace backend

#endif
