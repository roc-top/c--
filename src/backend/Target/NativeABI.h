#pragma once
#include <string>
namespace cminus { namespace ir { class Module; } }
namespace backend {
bool checkNativeABI(const cminus::ir::Module&, std::string&);
}
