#pragma once

#include <ostream>
#include <string>
#include <unordered_map>
#include <vector>

#include "ast.h"
#include "ir.h"
#include "semantic/analyzer.h"

namespace rx
{
    class IRGenerator {
    public:
        bool run(const Crate& crate, const SemanticAnalyzer& semantic, std::ostream& output);
    private:
        const SemanticAnalyzer* semantic_ = nullptr;
        std::ostream* output_ = nullptr;
        IRBuilder builder_;
        std::vector<std::unordered_map<std::string, IRPlace>> locals_;
        SemType returnType_;
        bool failed_ = false;
        void error(const std::string& message);
        std::string assign(const std::string& code);
        IRValue value(const std::string& code, const SemType& type);
        IRPlace temporary(const SemType& type);
        IRPlace spill(const IRValue& v);
        IRPlace dereference(IRPlace p);
        IRValue coerce(IRValue v, const SemType& target);
        std::string truth(const IRValue& v);
        IRValue sizeOf(const SemType& type);
        IRPlace field(const IRPlace& p, int index, const SemType& type);
        IRPlace element(const IRPlace& p, const IRValue& index);
        int fieldIndex(const SemType& type, const std::string& name);
        SemType fieldType(const SemType& type, int index);
        IRValue extract(const IRValue& v, int index, const SemType& type);
        IRValue insert(const IRValue& v, int index, const IRValue& member);

        IRValue emitBinary(const std::string& op, IRValue left, IRValue right);
        struct LoopTarget {
            std::string continueLabel;
            std::string breakLabel;
            IRPlace result;
            bool hasResult = false;
            int breaks = 0;
        };
        std::vector<LoopTarget> loops_;
        void emitFunction(const FunctionItem& function);
        IRValue emitExpr(const Expr& expr, const SemType* expected = nullptr);
        IRValue emitRaw(const Expr& expr);
        IRValue emitIf(const IfExpr& expr);
        IRValue emitLogical(const BinaryExpr& expr);
        IRValue emitLoop(const Expr& body, const Expr* cond, const SemType& type);
        IRPlace emitPlace(const Expr& expr);
        IRValue load(const IRPlace& place);
        void store(const IRPlace& place, const IRValue& value);
        IRValue emitBlock(const Block& block);
        void emitStmt(const Stmt& statement);
        std::unordered_map<std::string, const FunctionItem*> functions_;
        SemType containerType(const PathSegment& segment);
        SemType pathType(const PathSegment& segment);
        IRValue emitVector(const std::string& method, IRPlace place, const std::vector<IRValue>& args);
        IRValue emitCall(const CallExpr& call);


        std::unordered_map<const FunctionItem*, std::string> names_;
        std::unordered_map<const FunctionItem*, SemType> structures_;
        std::unordered_map<std::string, SemType> types_;
        SemType selfType_;
        std::string pathKey(const Path& path);
        SemType parameterType(const FunctionItem& function, std::size_t i);
        IRValue emitInvoke(const FunctionItem& function, const std::vector<IRValue>& args);
        IRValue emitMethod(const MethodCallExpr& call);

        std::vector<SemType> clones_;
        std::vector<SemType> equals_;

        bool supportsClone(const SemType& type);

        IRValue clone(const IRValue& source);
        IRValue equal(const IRValue& first, const IRValue& second);

        void emitClone(std::size_t index);
        void emitEqual(std::size_t index);
        void emitRuntime();
    };
}
