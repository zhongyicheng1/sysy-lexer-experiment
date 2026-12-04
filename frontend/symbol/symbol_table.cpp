#include <frontend/symbol/symbol_table.h>
#include <debug.h>

namespace FE::Sym
{
    // 重置：清空所有作用域，只保留全局层
    void SymTable::reset_impl()
    {
        scopes.clear();
        // 全局作用域始终存在，reset 后回到全局作用域
        scopes.emplace_back();
    }

    // 进入新作用域：压入一层空 map
    void SymTable::enterScope_impl() { scopes.emplace_back(); }

    // 退出当前作用域：弹出栈顶；全局层不允许退出
    void SymTable::exitScope_impl()
    {
        // 全局作用域不允许被退出
        ASSERT(scopes.size() > 1 && "Cannot exit the global scope");
        scopes.pop_back();
    }

    // 把符号写入当前作用域，并记录它声明的深度
    void SymTable::addSymbol_impl(Entry* entry, FE::AST::VarAttr& attr)
    {
        ASSERT(!scopes.empty() && "Symbol table has no scope");
        ASSERT(entry != nullptr && "Cannot add a null symbol");

        // 记录声明所在作用域，供语义检查器判断“同层重定义”
        attr.scopeLevel   = getScopeDepth_impl();
        scopes.back()[entry] = attr;
    }

    // 查找符号：从最内层向外找，第一次命中即返回（实现遮蔽）
    FE::AST::VarAttr* SymTable::getSymbol_impl(Entry* entry)
    {
        if (!entry) return nullptr;

        // 从最内层作用域向外查找，实现内层遮蔽
        for (auto it = scopes.rbegin(); it != scopes.rend(); ++it)
        {
            auto found = it->find(entry);
            if (found != it->end()) return &found->second;
        }
        return nullptr;
    }

    // 当前是否只有全局层
    bool SymTable::isGlobalScope_impl() { return scopes.size() <= 1; }

    // 当前作用域深度：全局层为 0，每进一层加 1
    int SymTable::getScopeDepth_impl() { return scopes.empty() ? 0 : static_cast<int>(scopes.size()) - 1; }
}  // namespace FE::Sym
