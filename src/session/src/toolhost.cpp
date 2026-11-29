#include "oly/session/toolhost.hpp"

namespace oly::session {

void ToolHost::declare(tool::ToolDecl d) {
    for (auto& e : decls_) {
        if (e.name == d.name) {
            e = std::move(d);   // 同名覆盖（清单重载）
            return;
        }
    }
    decls_.push_back(std::move(d));
}

bool ToolHost::tools_ready() const noexcept {
    if (catalog_ == nullptr) return true;   // 直接注册形态
    return catalog_->cached().complete;     // P17：不完整目录不冒充完整
}

tool::ToolGate ToolHost::begin_turn() const { return tool::ToolGate(decls_); }

}   // namespace oly::session
