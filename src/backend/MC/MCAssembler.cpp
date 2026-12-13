#include "MCAssembler.h"

#include "../X86/X86MCCodeEmitter.h"

#include <cstdio>

namespace backend {

void MCAsmStreamer::emitLabel(const std::string& label) {
    os_ << label << ":\n";
}

void MCAsmStreamer::emitInstruction(const MCInst& inst) {
    // 这里不再输出占位文本：把指令真正编码成字节，按十六进制逐个写出。
    // 分支/调用产生的修正项尚未解析，先把占位位移写出来（全 0），
    // 由 MC 对象层在已知地址后回填。
    X86MCCodeEmitter emitter;
    MCEncodedInst encoded;
    std::string error;
    char buf[8];
    if (!emitter.encode(inst, encoded, error)) {
        os_ << "  # 编码失败: " << error << "\n";
        return;
    }
    os_ << "  ";
    for (uint8_t byte : encoded.bytes) {
        std::snprintf(buf, sizeof buf, "%02x", byte);
        os_ << buf;
    }
    os_ << "\n";
}

} // namespace backend
