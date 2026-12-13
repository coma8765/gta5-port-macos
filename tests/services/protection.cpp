#include "services/protection.hpp"

using namespace ps5;
int main() {
    loader::Binding b;
    b.symbol = "vSMAm3cxYTY#C#D";
    b.type = 7;
    b.value = 0x4000;
    b.required = {"libkernel.prx", 0x209, "257/1", loader::SymbolKind::function, b.symbol};
    b.selected = loader::Provider{b.required, loader::ProviderSource::runtime, b.value};
    b.decision = loader::BindingDecision::bound;
    if (!services::mprotect_binding(b, 0x4000) || services::mprotect_binding(b, 0x4001)) return 1;
    b.selected->identity.module = "libc.prx";
    if (services::mprotect_binding(b, 0x4000)) return 1;
    b.selected->identity = b.required;
    b.deferred = true;
    if (services::mprotect_binding(b, 0x4000)) return 1;
}
