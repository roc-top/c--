#ifndef cminus_backend_IRTranslator_h
#define cminus_backend_IRTranslator_h

#include "../CodeGen/MachineFunction.h"
#include <string>
#include <vector>

namespace cminus { namespace ir { class Module; } }
namespace backend { namespace sd { class SelectionDAG; } }

namespace backend {

class IRTranslator {
public:
    bool translate(const sd::SelectionDAG& dag, MachineFunction& function, std::string& error);
    bool translate(const std::vector<sd::SelectionDAG>& dags,
                   std::vector<MachineFunction>& functions,
                   std::string& error);
};

} // namespace backend

#endif
