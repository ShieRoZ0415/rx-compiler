#include "generator.h"

#include <iostream>
#include <cassert>
#include <memory>

namespace rx
{
    static SemType pointerType();

    bool IRGenerator::run(const Crate& crate, const SemanticAnalyzer& semantic, std::ostream& output) {
        semantic_ = &semantic;
        output_ = &output;
        failed_ = false;
        locals_.clear();
        loops_.clear();
        functions_.clear();
        names_.clear();
        structures_.clear();
        types_.clear();
        clones_.clear();
        equals_.clear();
        selfType_ = neverType();

        if (!semantic.ok()) {
            error("semantic 未通过");
            return false;
        }

        for (const auto& item : crate.items) {
            if (const auto* s = dynamic_cast<const StructItem*>(item.get())) {
                SemType t;
                t.kind = TypeKind::Struct;
                t.structDef = s;
                types_[s->name] = t;
            }

            if (const auto* f = dynamic_cast<const FunctionItem*>(item.get())) {
                functions_[f->name] = f;
                names_[f] = "@rx." + f->name;
            }

            if (const auto* impl = dynamic_cast<const ImplItem*>(item.get())) {
                const SemType* t = impl->selfType
                                       ? semantic.resolvedType(*impl->selfType)
                                       : nullptr;

                if (!t || t->kind != TypeKind::Struct || !t->structDef) {
                    error("impl 缺少结构体类型");
                    return false;
                }

                for (const auto& member : impl->items) {
                    if (const auto* f = dynamic_cast<const FunctionItem*>(member.get())) {
                        std::string owner = t->structDef->name;
                        functions_[owner + "::" + f->name] = f;
                        names_[f] = "@rx." + owner + "." + f->name;
                        structures_[f] = *t;
                    }
                }
            }
        }

        auto main = functions_.find("main");

        if (main == functions_.end() || !main->second->parameters.empty()) {
            error("main 缺失或包含参数");
            return false;
        }

        if (main->second->resultType) {
            const SemType* t = semantic.resolvedType(*main->second->resultType);

            if (!t || t->kind != TypeKind::Unit) {
                error("main 必须返回 unit");
                return false;
            }
        }

        output << "%rx.vec = type { ptr, i32, i32 }\n";

        for (const auto& item : crate.items) {
            const auto* s = dynamic_cast<const StructItem*>(item.get());

            if (!s) continue;

            output << llvmType(types_.at(s->name)) << " = type { ";

            for (std::size_t i = 0; i < s->fields.size(); ++i) {
                const SemType* t = semantic.resolvedType(*s->fields[i].type);

                if (!t || llvmType(*t).empty()) {
                    error("结构体字段缺少类型");
                    return false;
                }

                if (i) output << ", ";

                output << llvmType(*t);
            }

            output << " }\n";
        }

        emitRuntime();

        for (const auto& item : crate.items) {
            if (const auto* f = dynamic_cast<const FunctionItem*>(item.get())) {
                emitFunction(*f);
                if (failed_) return false;
            }

            if (const auto* impl = dynamic_cast<const ImplItem*>(item.get())) {
                for (const auto& member : impl->items) {
                    if (const auto* f = dynamic_cast<const FunctionItem*>(member.get())) {
                        emitFunction(*f);
                        if (failed_) return false;
                    }
                }
            }
        }

        std::size_t c = 0;
        std::size_t e = 0;

        while (c < clones_.size() || e < equals_.size()) {
            if (c < clones_.size()) {
                emitClone(c++);
                if (failed_) return false;
            }

            if (e < equals_.size()) {
                emitEqual(e++);
                if (failed_) return false;
            }
        }
        builder_.beginFunction("define i32 @main()");
        builder_.emit("call void @rx.main()");
        builder_.endBlock("ret i32 0");
        builder_.finishFunction(output);

        return !failed_;
    }

    void IRGenerator::error(const std::string& message) {
        std::cerr << "IR error: " << message << "\n";
        failed_ = true;
    }

    SemType IRGenerator::containerType(const PathSegment& segment) {
        SemType result;

        if (segment.name == "Box") result.kind = TypeKind::Box;
        else if (segment.name == "Vec") result.kind = TypeKind::Vec;
        else {
            error("无法解析容器类型 " + segment.name);
            return neverType();
        }

        const SemType* inner = nullptr;

        for (const auto& arg : segment.args) {
            if (arg.isLifetime) continue;

            if (!arg.type || inner) {
                error("容器类型参数不合法");
                return neverType();
            }

            inner = semantic_->resolvedType(*arg.type);

            if (!inner) {
                error("无法解析容器元素类型");
                return neverType();
            }
        }

        if (!inner) {
            error("容器缺少元素类型");
            return neverType();
        }

        result.inner = std::make_shared<SemType>(*inner);
        return result;
    }

    SemType IRGenerator::pathType(const PathSegment& segment) {
        const std::string& name = segment.name;

        if (name == "Box" || name == "Vec")
            return containerType(segment);

        if (name == "i32") return intType();
        if (name == "u32") return uintType();
        if (name == "isize") return isizeType();
        if (name == "usize") return usizeType();
        if (name == "bool") return boolType();

        if (name == "Self" && selfType_.kind == TypeKind::Struct)
            return selfType_;

        auto it = types_.find(name);

        if (it != types_.end())
            return it->second;

        error("无法解析类型 " + name);
        return neverType();
    }

    void IRGenerator::emitRuntime() {
        *output_ << R"(
@rx.fmt.read = private constant [3 x i8] c"%d\00"
@rx.fmt.print = private constant [3 x i8] c"%d\00"
@rx.fmt.println = private constant [4 x i8] c"%d\0A\00"

declare i32 @scanf(ptr, ...)
declare i32 @printf(ptr, ...)
declare ptr @malloc(i32)
declare ptr @realloc(ptr, i32)
declare ptr @memmove(ptr, ptr, i32)

define i32 @rx.get_i32() {
entry:
  %slot = alloca i32
  store i32 0, ptr %slot
  call i32 (ptr, ...) @scanf(ptr @rx.fmt.read, ptr %slot)
  %value = load i32, ptr %slot
  ret i32 %value
}

define void @rx.print_i32(i32 %value) {
entry:
  call i32 (ptr, ...) @printf(ptr @rx.fmt.print, i32 %value)
  ret void
}

define void @rx.println_i32(i32 %value) {
entry:
  call i32 (ptr, ...) @printf(ptr @rx.fmt.println, i32 %value)
  ret void
}

)";
    }

    IRValue IRGenerator::load(const IRPlace& p) {
        if (p.type.kind == TypeKind::Unit)
            return {unitType(), "zeroinitializer"};
        assert(!p.address.empty());
        return value("load " + llvmType(p.type) + ", ptr " + p.address, p.type);
    }

    void IRGenerator::store(const IRPlace& p, const IRValue& v) {
        if (p.type.kind == TypeKind::Unit) return;
        assert(!p.address.empty());

        IRValue w = coerce(v, p.type);
        if (failed_ || builder_.isTerminated()) return;
        builder_.emit("store " + llvmType(p.type) + " " + w.operand + ", ptr " + p.address);
    }

    IRPlace IRGenerator::emitPlace(const Expr& expr) {
        if (failed_ || builder_.isTerminated()) return {neverType(), ""};

        if (const auto* path = dynamic_cast<const PathExpr*>(&expr)) {
            if (path->path.size() == 1) {
                const std::string& name = path->path[0].name;
                for (std::size_t i = locals_.size(); i > 0; --i) {
                    auto found = locals_[i - 1].find(name);
                    if (found != locals_[i - 1].end()) return found->second;
                }
            }
        }

        if (const auto* unary = dynamic_cast<const UnaryExpr*>(&expr)) {
            if (unary->op == "*") {
                IRValue pointer = emitExpr(*unary->operand);
                if (failed_ || builder_.isTerminated()) return {neverType(), ""};
                if ((pointer.type.kind != TypeKind::Ref && pointer.type.kind != TypeKind::Box) || !pointer.type.inner) {
                    error("解引用目标不是有效引用或 Box");
                    return {neverType(), ""};
                }
                return {*pointer.type.inner, pointer.operand};
            }
        }

        if (const auto* projection = dynamic_cast<const FieldAccessExpr*>(&expr)) {
            IRPlace base = emitPlace(*projection->receiver);
            if (failed_ || builder_.isTerminated()) return {neverType(), ""};

            base = dereference(base);
            if (failed_) return {neverType(), ""};

            int index = fieldIndex(base.type, projection->field);
            if (failed_ || index < 0) return {neverType(), ""};

            SemType member = fieldType(base.type, index);
            if (failed_) return {neverType(), ""};

            return field(base, index, member);
        }

        if (const auto* indexed = dynamic_cast<const IndexExpr*>(&expr)) {
            IRPlace base = emitPlace(*indexed->base);
            if (failed_ || builder_.isTerminated()) return {neverType(), ""};

            base = dereference(base);
            if (failed_) return {neverType(), ""};

            IRValue index = emitExpr(*indexed->index);
            if (failed_ || builder_.isTerminated()) return {neverType(), ""};

            return element(base, index);
        }

        IRValue source = emitExpr(expr);
        if (failed_ || builder_.isTerminated()) return {neverType(), ""};

        return spill(source);
    }

    IRValue IRGenerator::emitExpr(const Expr& expr, const SemType* expected) {
        if (failed_ || builder_.isTerminated()) return {neverType(), ""};

        IRValue v = emitRaw(expr);
        if (expected && !failed_ && !builder_.isTerminated() &&
            v.type.kind != TypeKind::Never)
            v = coerce(v, *expected);

        return v;
    }

    IRValue IRGenerator::emitRaw(const Expr& expr) {
        if (failed_ || builder_.isTerminated()) return {neverType(), ""};

        const SemType* type = semantic_->expressionType(expr);
        if (!type) {
            error("表达式缺少 semantic 类型记录");
            return {neverType(), ""};
        }

        if (const auto* integer = dynamic_cast<const IntegerLiteralExpr*>(&expr)) {
            std::string digits = integer->text;

            for (const std::string suffix : {"i32", "u32", "isize", "usize"}) {
                if (digits.size() >= suffix.size() &&
                    digits.compare(digits.size() - suffix.size(),
                                   suffix.size(), suffix) == 0) {
                    digits.resize(digits.size() - suffix.size());
                    break;
                }
            }

            int base = 10;
            std::size_t start = 0;

            if (digits.size() >= 2 && digits[0] == '0') {
                if (digits[1] == 'x') {
                    base = 16;
                    start = 2;
                }
                else if (digits[1] == 'o') {
                    base = 8;
                    start = 2;
                }
                else if (digits[1] == 'b') {
                    base = 2;
                    start = 2;
                }
            }

            unsigned long long value = 0;
            bool hasDigit = false;

            for (std::size_t i = start; i < digits.size(); ++i) {
                char c = digits[i];
                if (c == '_') continue;
                int digit = -1;
                if (c >= '0' && c <= '9')digit = c - '0';
                else if (c >= 'a' && c <= 'f')digit = c - 'a' + 10;
                else if (c >= 'A' && c <= 'F')digit = c - 'A' + 10;

                if (digit < 0 || digit >= base || value > (4294967295ULL - digit) / base) {
                    error("整数字面量无效");
                    return {neverType(), ""};
                }

                value = value * base + digit;
                hasDigit = true;
            }

            if (!hasDigit) {
                error("整数字面量缺少数字");
                return {neverType(), ""};
            }

            return {*type, std::to_string(value)};
        }
        if (const auto* boolean = dynamic_cast<const BooleanLiteralExpr*>(&expr)) {
            if (boolean->value) return {*type, "1"};
            return {*type, "0"};
        }
        if (dynamic_cast<const UnitExpr*>(&expr)) return {unitType(), "zeroinitializer"};
        if (const auto* block = dynamic_cast<const Block*>(&expr)) return emitBlock(*block);
        if (const auto* cond = dynamic_cast<const IfExpr*>(&expr)) return emitIf(*cond);
        if (const auto* loop = dynamic_cast<const LoopExpr*>(&expr)) return emitLoop(*loop->body, nullptr, *type);
        if (const auto* loop = dynamic_cast<const WhileExpr*>(&expr))
            return emitLoop(
                *loop->body, loop->condition.get(), *type);
        if (const auto* stopped = dynamic_cast<const BreakExpr*>(&expr)) {
            if (loops_.empty()) {
                error("break 不在循环内");
                return {neverType(), ""};
            }
            std::size_t i = loops_.size() - 1;
            IRValue v{unitType(), "zeroinitializer"};
            if (stopped->value) v = emitExpr(*stopped->value);
            if (failed_ || builder_.isTerminated()) return {neverType(), ""};
            if (loops_[i].hasResult) store(loops_[i].result, v);
            if (failed_) return {neverType(), ""};
            ++loops_[i].breaks;
            builder_.endBlock("br label %" + loops_[i].breakLabel);
            return {neverType(), ""};
        }
        if (dynamic_cast<const ContinueExpr*>(&expr)) {
            if (loops_.empty()) {
                error("continue 不在循环内");
                return {neverType(), ""};
            }
            builder_.endBlock("br label %" + loops_.back().continueLabel);
            return {neverType(), ""};
        }
        if (const auto* path = dynamic_cast<const PathExpr*>(&expr)) {
            if (path->path.size() == 1) {
                for (std::size_t i = locals_.size(); i > 0; --i) {
                    auto it = locals_[i - 1].find(path->path.front().name);

                    if (it != locals_[i - 1].end()) {
                        return load(it->second);
                    }
                }
            }

            std::string key = pathKey(path->path);

            if (failed_) return {neverType(), ""};

            SemType t;
            long long n = 0;

            if (semantic_->constantValue(key, t, n)) {
                if (t.kind == TypeKind::Unit) {
                    return {t, "zeroinitializer"};
                }

                return {t, std::to_string(n)};
            }

            error("未找到路径 " + key);
            return {neverType(), ""};
        }
        if (dynamic_cast<const FieldAccessExpr*>(&expr) || dynamic_cast<const IndexExpr*>(&expr)) {
            IRPlace place = emitPlace(expr);
            if (failed_ || builder_.isTerminated()) return {neverType(), ""};
            return load(place);
        }
        if (const auto* binary = dynamic_cast<const BinaryExpr*>(&expr)) {
            if (binary->op == "&&" || binary->op == "||") return emitLogical(*binary);

            IRValue left = emitExpr(*binary->lhs);
            if (failed_ || builder_.isTerminated()) {
                return {neverType(), ""};
            }

            IRValue right = emitExpr(*binary->rhs);
            if (failed_ || builder_.isTerminated()) {
                return {neverType(), ""};
            }

            return emitBinary(binary->op, left, right);
        }
        if (const auto* unary = dynamic_cast<const UnaryExpr*>(&expr)) {
            if (unary->op == "&" || unary->op == "&mut" ||
                unary->op == "&&" || unary->op == "&&mut") {
                IRPlace place = emitPlace(*unary->operand);
                if (failed_ || builder_.isTerminated()) return {neverType(), ""};

                SemType raw;
                raw.kind = TypeKind::Ref;
                raw.isMutable = unary->op == "&mut" || unary->op == "&&mut";
                raw.inner = std::make_shared<SemType>(place.type);

                IRValue reference{raw, place.address};

                if (unary->op == "&&" || unary->op == "&&mut") {
                    SemType outer;
                    outer.kind = TypeKind::Ref;
                    outer.inner = std::make_shared<SemType>(raw);
                    IRPlace temp = spill(reference);
                    if (failed_) return {neverType(), ""};
                    reference = {outer, temp.address};
                }

                return coerce(reference, *type);
            }

            if (unary->op == "*") {
                IRPlace place = emitPlace(expr);
                if (failed_ || builder_.isTerminated()) return {neverType(), ""};
                return load(place);
            }

            if (unary->op != "-" && unary->op != "!") {
                error("暂不支持一元运算符: " + unary->op);
                return {neverType(), ""};
            }

            IRValue operand = emitExpr(*unary->operand);
            if (failed_ || builder_.isTerminated()) return {neverType(), ""};

            if (operand.type.kind == TypeKind::Ref && operand.type.inner) {
                operand = load({*operand.type.inner, operand.operand});
                if (failed_) return {neverType(), ""};
            }

            bool integer = isInteger(operand.type);
            bool boolean = operand.type.kind == TypeKind::Bool;

            if (!integer && !boolean) {
                error("暂不支持这些类型的一元运算");
                return {neverType(), ""};
            }

            std::string result = builder_.newTemp();
            std::string typeText = llvmType(operand.type);

            if (unary->op == "-") {
                builder_.emit(result + " = sub " + typeText + " 0, " + operand.operand);
            }
            else {
                std::string mask = boolean ? "1" : "-1";
                builder_.emit(result + " = xor " + typeText + " " + operand.operand + ", " + mask);
            }

            return {operand.type, result};
        }
        if (const auto* assignment = dynamic_cast<const AssignmentExpr*>(&expr)) {
            if (assignment->op == "=") {
                IRValue value = emitExpr(*assignment->rhs);
                if (failed_ || builder_.isTerminated()) {
                    return {neverType(), ""};
                }

                IRPlace place = emitPlace(*assignment->lhs);
                if (failed_ || builder_.isTerminated()) {
                    return {neverType(), ""};
                }

                store(place, value);
                if (failed_) return {neverType(), ""};
            }
            else {
                IRPlace place = emitPlace(*assignment->lhs);
                if (failed_ || builder_.isTerminated()) {
                    return {neverType(), ""};
                }

                IRValue left = load(place);
                IRValue right = emitExpr(*assignment->rhs);
                if (failed_ || builder_.isTerminated()) {
                    return {neverType(), ""};
                }
                while (right.type.kind == TypeKind::Ref && !right.type.isMutable && right.type.inner) {
                    right = load({*right.type.inner, right.operand});
                    if (failed_) return {neverType(), ""};
                }
                std::string op = assignment->op;
                op.pop_back();

                IRValue result = emitBinary(op, left, right);
                if (failed_) {
                    return {neverType(), ""};
                }

                store(place, result);
            }

            return {unitType(), "zeroinitializer"};
        }
        if (const auto* returned = dynamic_cast<const ReturnExpr*>(&expr)) {
            IRValue value{unitType(), "zeroinitializer"};

            if (returned->value) {
                value = emitExpr(*returned->value, &returnType_);

                if (failed_ || builder_.isTerminated()) {
                    return {neverType(), ""};
                }
            }

            if (!sameType(returnType_, value.type)) {
                error("暂不支持这个 return 中的类型转换");
                return {neverType(), ""};
            }

            if (returnType_.kind == TypeKind::Unit) {
                builder_.endBlock("ret void");
            }
            else {
                builder_.endBlock("ret " + llvmType(returnType_) + " " + value.operand);
            }

            return {neverType(), ""};
        }
        if (const auto* call = dynamic_cast<const CallExpr*>(&expr)) {
            return emitCall(*call);
        }
        if (const auto* call = dynamic_cast<const MethodCallExpr*>(&expr)) {
            return emitMethod(*call);
        }
        if (const auto* cast = dynamic_cast<const CastExpr*>(&expr)) {
            IRValue value = emitExpr(*cast->value);
            if (failed_ || builder_.isTerminated()) {
                return {neverType(), ""};
            }

            const SemType* target = semantic_->resolvedType(*cast->type);
            if (!target || !isInteger(*target)) {
                error("暂不支持这个转换目标类型");
                return {neverType(), ""};
            }

            if (isInteger(value.type)) {
                return {*target, value.operand};
            }

            if (value.type.kind == TypeKind::Bool) {
                std::string result = builder_.newTemp();
                builder_.emit(result + " = zext i8 " + value.operand + " to i32");
                return {*target, result};
            }

            error("暂不支持这个类型转换");
            return {neverType(), ""};
        }
        if (const auto* array = dynamic_cast<const ArrayExpr*>(&expr)) {
            if (type->kind != TypeKind::Array || !type->inner) {
                error("数组表达式类型错误");
                return {neverType(), ""};
            }

            IRPlace result = temporary(*type);

            if (array->repeat) {
                if (array->elements.empty()) {
                    error("重复数组缺少元素");
                    return {neverType(), ""};
                }

                IRValue member = emitExpr(*array->elements.front(), type->inner.get());
                if (failed_ || builder_.isTerminated()) return {neverType(), ""};

                for (int i = 0; i < type->arrayLength; ++i) {
                    store(element(result, {usizeType(), std::to_string(i)}), member);
                    if (failed_) return {neverType(), ""};
                }
            }
            else {
                for (std::size_t i = 0; i < array->elements.size(); ++i) {
                    IRValue member = emitExpr(*array->elements[i], type->inner.get());
                    if (failed_ || builder_.isTerminated()) return {neverType(), ""};

                    store(element(result, {usizeType(), std::to_string(i)}), member);
                    if (failed_) return {neverType(), ""};
                }
            }

            return load(result);
        }
        if (const auto* structure = dynamic_cast<const StructExpr*>(&expr)) {
            if (type->kind != TypeKind::Struct || !type->structDef ||
                structure->fields.size() != structure->values.size()) {
                error("结构体表达式类型错误");
                return {neverType(), ""};
            }

            IRPlace result = temporary(*type);

            for (std::size_t i = 0; i < structure->fields.size(); ++i) {
                int index = fieldIndex(*type, structure->fields[i]);
                if (failed_ || index < 0) return {neverType(), ""};

                SemType member = fieldType(*type, index);
                if (failed_) return {neverType(), ""};

                IRValue value = emitExpr(*structure->values[i], &member);
                if (failed_ || builder_.isTerminated()) return {neverType(), ""};

                store(field(result, index, member), value);
                if (failed_) return {neverType(), ""};
            }

            return load(result);
        }
        error("暂不支持这个表达式的 IR 生成");
        return {neverType(), ""};
    }

    IRValue IRGenerator::emitIf(const IfExpr& expr) {
        const SemType* type = semantic_->expressionType(expr);
        if (!type) {
            error("if 缺少类型");
            return {neverType(), ""};
        }
        IRValue cond = emitExpr(*expr.condition);
        if (failed_ || builder_.isTerminated()) return {neverType(), ""};
        std::string test = truth(cond);
        if (failed_) return {neverType(), ""};
        std::string yes = builder_.newLabel("then");
        std::string no = builder_.newLabel("else");
        std::string end = builder_.newLabel("merge");
        bool hasValue = type->kind != TypeKind::Unit && type->kind != TypeKind::Never;
        IRPlace result;
        if (hasValue) result = temporary(*type);
        builder_.endBlock("br i1 " + test + ", label %" + yes + ", label %" + no);
        int incoming = 0;
        builder_.beginBlock(yes);
        IRValue left = emitExpr(*expr.thenBranch);
        if (failed_) return {neverType(), ""};
        if (!builder_.isTerminated()) {
            if (hasValue) store(result, left);
            if (failed_) return {neverType(), ""};
            builder_.endBlock("br label %" + end);
            ++incoming;
        }
        builder_.beginBlock(no);
        IRValue right{unitType(), "zeroinitializer"};
        if (expr.elseBranch) right = emitExpr(*expr.elseBranch);
        if (failed_) return {neverType(), ""};
        if (!builder_.isTerminated()) {
            if (hasValue) store(result, right);
            if (failed_) return {neverType(), ""};
            builder_.endBlock("br label %" + end);
            ++incoming;
        }
        if (!incoming) return {neverType(), ""};
        builder_.beginBlock(end);
        if (hasValue) return load(result);
        return {unitType(), "zeroinitializer"};
    }

    IRValue IRGenerator::emitLogical(const BinaryExpr& expr) {
        IRValue left = emitExpr(*expr.lhs);
        if (failed_ || builder_.isTerminated()) return {neverType(), ""};
        IRPlace result = spill(left);
        if (failed_) return {neverType(), ""};
        std::string test = truth(left);
        if (failed_) return {neverType(), ""};
        std::string rhs = builder_.newLabel("rhs");
        std::string end = builder_.newLabel("logical");
        std::string yes = expr.op == "&&" ? rhs : end;
        std::string no = expr.op == "&&" ? end : rhs;
        builder_.endBlock("br i1 " + test + ", label %" + yes + ", label %" + no);
        builder_.beginBlock(rhs);
        IRValue right = emitExpr(*expr.rhs);
        if (failed_) return {neverType(), ""};
        if (!builder_.isTerminated()) {
            store(result, right);
            if (failed_) return {neverType(), ""};
            builder_.endBlock("br label %" + end);
        }
        builder_.beginBlock(end);
        return load(result);
    }

    IRValue IRGenerator::emitLoop(const Expr& body, const Expr* cond, const SemType& type) {
        LoopTarget target;
        target.continueLabel = builder_.newLabel("condition");
        target.breakLabel = builder_.newLabel("exit");
        target.hasResult = !cond && type.kind != TypeKind::Unit && type.kind != TypeKind::Never;
        if (target.hasResult) target.result = temporary(type);
        std::string block = builder_.newLabel("body");
        builder_.endBlock("br label %" + target.continueLabel);
        builder_.beginBlock(target.continueLabel);
        if (cond) {
            IRValue test = emitExpr(*cond);
            if (failed_ || builder_.isTerminated()) return {neverType(), ""};
            std::string c = truth(test);
            if (failed_) return {neverType(), ""};
            builder_.endBlock("br i1 " + c + ", label %" + block + ", label %" + target.breakLabel);
        }
        else {
            builder_.endBlock("br label %" + block);
        }
        loops_.push_back(target);
        builder_.beginBlock(block);
        emitExpr(body);
        if (failed_) {
            loops_.pop_back();
            return {neverType(), ""};
        }
        if (!builder_.isTerminated()) builder_.endBlock("br label %" + target.continueLabel);
        target = loops_.back();
        loops_.pop_back();
        if (!cond && target.breaks == 0) return {neverType(), ""};
        builder_.beginBlock(target.breakLabel);
        if (target.hasResult) return load(target.result);
        return {unitType(), "zeroinitializer"};
    }

    void IRGenerator::emitStmt(const Stmt& statement) {
        if (failed_ || builder_.isTerminated()) return;

        if (const auto* let = dynamic_cast<const LetStmt*>(&statement)) {
            if (!let->initializer) {
                error("暂不支持没有初始化值的 let");
                return;
            }

            const SemType* declared = nullptr;
            if (let->type) {
                declared = semantic_->resolvedType(*let->type);
                if (!declared) {
                    error("let 类型标注缺少 semantic 记录");
                    return;
                }
            }

            IRValue value = emitExpr(*let->initializer, declared);
            if (failed_ || builder_.isTerminated()) return;

            SemType type;
            if (declared) type = *declared;
            else type = value.type;
            if (!sameType(type, value.type)) {
                error("暂不支持这个 let 初始化中的类型转换");
                return;
            }

            std::string address = builder_.newTemp();
            std::string typeText = llvmType(type);
            if (typeText.empty()) {
                error("无法生成局部变量类型");
                return;
            }

            builder_.emitAlloca(address + " = alloca " + typeText);

            IRPlace place{type, address};
            store(place, value);
            locals_.back()[let->name] = place;
            return;
        }

        if (const auto* expression = dynamic_cast<const ExprStmt*>(&statement)) {
            emitExpr(*expression->expression);
            return;
        }
        if (dynamic_cast<const EmptyStmt*>(&statement)) return;
        error("暂不支持这个语句的 IR 生成");
    }

    IRValue IRGenerator::emitBlock(const Block& block) {
        locals_.emplace_back();

        IRValue result{unitType(), "zeroinitializer"};

        for (std::size_t i = 0; i < block.statements.size(); ++i) {
            if (failed_ || builder_.isTerminated()) {
                break;
            }

            const auto* stmt =
                dynamic_cast<const ExprStmt*>(block.statements[i].get());

            if (stmt && !stmt->hasSemicolon && !block.tail && i + 1 == block.statements.size()) {
                result = emitExpr(*stmt->expression);
            }
            else {
                emitStmt(*block.statements[i]);
            }
        }

        if (!failed_ && !builder_.isTerminated() && block.tail) {
            result = emitExpr(*block.tail);
        }

        if (builder_.isTerminated()) {
            result = {neverType(), ""};
        }

        locals_.pop_back();
        return result;
    }

    IRValue IRGenerator::emitBinary(const std::string& op, IRValue left, IRValue right) {
        if (op == "==" || op == "!=") {
            IRValue result = equal(left, right);

            if (failed_)
                return {neverType(), ""};

            if (op == "!=")
                return value(
                    "xor i8 " + result.operand + ", 1",
                    boolType()
                );

            return result;
        }
        bool ordering = op == "<" || op == "<=" || op == ">" || op == ">=";

        if (ordering && left.type.kind == TypeKind::Ref && right.type.kind == TypeKind::Ref) {
            if (ordering && !sameType(left.type, right.type)) {
                right = coerce(right, left.type);
                if (failed_) return {neverType(), ""};
            }

            while (left.type.kind == TypeKind::Ref && left.type.inner && right.type.kind == TypeKind::Ref && right.type.
                inner) {
                left = load({*left.type.inner, left.operand});
                right = load({*right.type.inner, right.operand});

                if (failed_) return {neverType(), ""};
            }
        }
        else if (!ordering) {
            if (left.type.kind == TypeKind::Ref && !left.type.isMutable && left.type.inner && (
                isInteger(*left.type.inner) || left.type.inner->kind == TypeKind::Bool)) {
                left = load({*left.type.inner, left.operand});
            }

            if (right.type.kind == TypeKind::Ref && !right.type.isMutable && right.type.inner && (
                isInteger(*right.type.inner) || right.type.inner->kind == TypeKind::Bool)) {
                right = load({*right.type.inner, right.operand});
            }
            if (failed_) return {neverType(), ""};
        }
        bool integer = isInteger(left.type);
        bool boolean = left.type.kind == TypeKind::Bool;
        bool shift = op == "<<" || op == ">>";
        if ((!integer && !boolean) || (!shift && !sameType(left.type, right.type)) || (shift && (!integer || !
            isInteger(right.type)))) {
            error("暂不支持这些类型的二元运算");
            return {neverType(), ""};
        }

        bool signedInteger = left.type.kind == TypeKind::Int || left.type.kind == TypeKind::Isize;
        std::string instruction;
        std::string predicate;
        if (op == "<") {
            predicate = "ult";
            if (signedInteger) predicate = "slt";
        }
        else if (op == "<=") {
            predicate = "ule";
            if (signedInteger) predicate = "sle";
        }
        else if (op == ">") {
            predicate = "ugt";
            if (signedInteger) predicate = "sgt";
        }
        else if (op == ">=") {
            predicate = "uge";
            if (signedInteger) predicate = "sge";
        }

        std::string type = llvmType(left.type);
        if (!predicate.empty()) {
            std::string compared = builder_.newTemp();
            builder_.emit(compared + " = icmp " + predicate + " " + type + " " + left.operand + ", " + right.operand);

            std::string result = builder_.newTemp();
            builder_.emit(result + " = zext i1 " + compared + " to i8");
            return {boolType(), result};
        }

        if (op == "&") instruction = "and";
        else if (op == "|") instruction = "or";
        else if (op == "^") instruction = "xor";
        else if (integer) {
            if (op == "+") instruction = "add";
            else if (op == "-") instruction = "sub";
            else if (op == "*") instruction = "mul";
            else if (op == "/") {
                if (signedInteger) instruction = "sdiv";
                else instruction = "udiv";
            }
            else if (op == "%") {
                if (signedInteger) instruction = "srem";
                else instruction = "urem";
            }
            else if (op == "<<") instruction = "shl";
            else if (op == ">>") {
                if (signedInteger) instruction = "ashr";
                else instruction = "lshr";
            }
        }

        if (instruction.empty()) {
            error("暂不支持二元运算符: " + op);
            return {neverType(), ""};
        }

        std::string rightOperand = right.operand;
        if (shift) {
            rightOperand = builder_.newTemp();
            builder_.emit(rightOperand + " = and i32 " + right.operand + ", 31");
        }

        std::string result = builder_.newTemp();
        builder_.emit(result + " = " + instruction + " " + type + " " + left.operand + ", " + rightOperand);
        return {left.type, result};
    }

    void IRGenerator::emitFunction(const FunctionItem& function) {
        locals_.clear();
        locals_.emplace_back();
        loops_.clear();
        selfType_ = neverType();

        auto owner = structures_.find(&function);

        if (owner != structures_.end()) {
            selfType_ = owner->second;
        }

        auto name = names_.find(&function);

        if (name == names_.end() || !function.body) {
            error("函数缺少名称或函数体");
            return;
        }

        returnType_ = unitType();

        if (function.resultType) {
            const SemType* t = semantic_->resolvedType(*function.resultType);

            if (!t) {
                error("函数缺少返回类型");
                return;
            }

            returnType_ = *t;
        }

        std::string ret = returnType_.kind == TypeKind::Unit
                              ? "void"
                              : llvmType(returnType_);

        if (ret.empty()) {
            error("无效的函数返回类型");
            return;
        }

        std::string header = "define " + ret + " " + name->second + "(";
        std::vector<SemType> types;

        for (std::size_t i = 0; i < function.parameters.size(); ++i) {
            SemType t = parameterType(function, i);

            if (failed_) return;

            std::string ir = llvmType(t);

            if (ir.empty()) {
                error("无效的参数类型");
                return;
            }

            if (i) header += ", ";

            header += ir + " %arg" + std::to_string(i);
            types.push_back(t);
        }

        builder_.beginFunction(header + ")");

        for (std::size_t i = 0; i < types.size(); ++i) {
            IRPlace p = spill({types[i], "%arg" + std::to_string(i)});

            if (failed_) return;

            locals_.back()[function.parameters[i].name] = p;
        }

        IRValue tail = emitBlock(*function.body);

        if (failed_) return;

        if (!builder_.isTerminated()) {
            tail = coerce(tail, returnType_);

            if (failed_) return;

            if (returnType_.kind == TypeKind::Unit) {
                builder_.endBlock("ret void");
            }
            else {
                builder_.endBlock("ret " + ret + " " + tail.operand);
            }
        }

        builder_.finishFunction(*output_);
        locals_.clear();
    }

    IRValue IRGenerator::emitCall(const CallExpr& call) {
        const auto* path = dynamic_cast<const PathExpr*>(call.callee.get());
        if (!path || path->path.empty()) {
            error("调用缺少函数路径");
            return {neverType(), ""};
        }

        if (path->path.size() == 1) {
            const std::string& name = path->path.front().name;

            if (name == "get_i32") {
                if (!call.args.empty()) {
                    error("get_i32 不接受参数");
                    return {neverType(), ""};
                }
                return value("call i32 @rx.get_i32()", intType());
            }

            if (name == "print_i32" || name == "println_i32") {
                if (call.args.size() != 1) {
                    error("输出函数需要一个参数");
                    return {neverType(), ""};
                }

                SemType expected = intType();
                IRValue argument = emitExpr(*call.args[0], &expected);

                if (failed_ || builder_.isTerminated())
                    return {neverType(), ""};

                builder_.emit("call void @rx." + name +
                    "(i32 " + argument.operand + ")");
                return {unitType(), "zeroinitializer"};
            }

            auto function = functions_.find(name);
            if (function == functions_.end()) {
                error("未找到函数 " + name);
                return {neverType(), ""};
            }

            const FunctionItem& target = *function->second;

            if (call.args.size() != target.parameters.size()) {
                error("函数参数数量错误");
                return {neverType(), ""};
            }

            std::vector<IRValue> args;

            for (std::size_t i = 0; i < call.args.size(); ++i) {
                SemType expected = parameterType(target, i);
                if (failed_) return {neverType(), ""};

                args.push_back(emitExpr(*call.args[i], &expected));

                if (failed_ || builder_.isTerminated())
                    return {neverType(), ""};
            }

            return emitInvoke(target, args);
        }

        if (path->path.size() != 2) {
            error("不支持的关联函数路径");
            return {neverType(), ""};
        }

        SemType type = pathType(path->path.front());
        if (failed_) return {neverType(), ""};

        const std::string& name = path->path.back().name;

        if (name == "clone") {
            bool inherent = type.kind == TypeKind::Struct && type.structDef && functions_.find(
                type.structDef->name + "::clone") != functions_.end();

            if (!inherent) {
                if (call.args.size() != 1 || !supportsClone(type)) {
                    error("clone 关联调用不合法");
                    return {neverType(), ""};
                }

                SemType reference;
                reference.kind = TypeKind::Ref;
                reference.isMutable = false;
                reference.inner = std::make_shared<SemType>(type);

                IRValue source = emitExpr(*call.args[0], &reference);

                if (failed_ || builder_.isTerminated())
                    return {neverType(), ""};

                return clone(load({type, source.operand}));
            }
        }
        // Vec::new()
        if (name == "new" && type.kind == TypeKind::Vec) {
            if (!call.args.empty()) {
                error("Vec::new 不接受参数");
                return {neverType(), ""};
            }
            return {type, "zeroinitializer"};
        }

        // Box::new(value)
        if (name == "new" && type.kind == TypeKind::Box) {
            if (!type.inner || call.args.size() != 1) {
                error("Box::new 需要一个匹配元素类型的参数");
                return {neverType(), ""};
            }

            IRValue initial = emitExpr(*call.args[0], type.inner.get());
            if (failed_ || builder_.isTerminated())
                return {neverType(), ""};

            IRValue bytes = sizeOf(*type.inner);
            if (failed_) return {neverType(), ""};

            IRValue pointer = value(
                "call ptr @malloc(i32 " + bytes.operand + ")",
                pointerType()
            );

            if (failed_) return {neverType(), ""};

            store({*type.inner, pointer.operand}, initial);
            if (failed_) return {neverType(), ""};

            return {type, pointer.operand};
        }

        // Vec 的关联函数调用
        if (type.kind == TypeKind::Vec) {
            bool isVectorMethod =
                name == "len" || name == "is_empty" ||
                name == "push" || name == "remove";

            if (!isVectorMethod || !type.inner) {
                error("无法生成 Vec 关联调用 " + name);
                return {neverType(), ""};
            }

            bool mutableReceiver = name == "push" || name == "remove";

            std::size_t expectedCount =
                (name == "push" || name == "remove") ? 2 : 1;

            if (call.args.size() != expectedCount) {
                error("Vec 关联方法参数数量错误: " + name);
                return {neverType(), ""};
            }

            SemType reference;
            reference.kind = TypeKind::Ref;
            reference.isMutable = mutableReceiver;
            reference.inner = std::make_shared<SemType>(type);

            IRValue receiver = emitExpr(*call.args[0], &reference);

            if (failed_ || builder_.isTerminated())
                return {neverType(), ""};

            std::vector<IRValue> args;

            if (expectedCount == 2) {
                SemType expected =
                    name == "push" ? *type.inner : usizeType();

                args.push_back(emitExpr(*call.args[1], &expected));

                if (failed_ || builder_.isTerminated())
                    return {neverType(), ""};
            }

            IRPlace place = dereference(spill(receiver));

            if (failed_ || place.type.kind != TypeKind::Vec)
                return {neverType(), ""};

            return emitVector(name, place, args);
        }

        // 结构体关联函数
        if (type.kind == TypeKind::Struct && type.structDef) {
            std::string key = type.structDef->name + "::" + name;

            auto function = functions_.find(key);
            if (function == functions_.end()) {
                error("未找到关联函数 " + key);
                return {neverType(), ""};
            }

            const FunctionItem& target = *function->second;

            if (call.args.size() != target.parameters.size()) {
                error("关联函数参数数量错误");
                return {neverType(), ""};
            }

            std::vector<IRValue> args;

            for (std::size_t i = 0; i < call.args.size(); ++i) {
                SemType expected = parameterType(target, i);
                if (failed_) return {neverType(), ""};

                args.push_back(emitExpr(*call.args[i], &expected));

                if (failed_ || builder_.isTerminated())
                    return {neverType(), ""};
            }

            return emitInvoke(target, args);
        }

        error("无法生成关联调用 " + name);
        return {neverType(), ""};
    }

    static SemType pointerType() {
        SemType type;
        type.kind = TypeKind::Ref;
        type.inner = std::make_shared<SemType>(unitType());
        return type;
    }

    std::string IRGenerator::assign(const std::string& code) {
        std::string name = builder_.newTemp();
        builder_.emit(name + " = " + code);
        return name;
    }

    IRValue IRGenerator::value(const std::string& code, const SemType& type) {
        return {type, assign(code)};
    }

    IRPlace IRGenerator::temporary(const SemType& type) {
        std::string addr = builder_.newTemp();
        builder_.emitAlloca(addr + " = alloca " + llvmType(type));
        return {type, addr};
    }

    IRPlace IRGenerator::spill(const IRValue& v) {
        IRPlace p = temporary(v.type);
        store(p, v);
        return p;
    }

    IRPlace IRGenerator::dereference(IRPlace p) {
        while (p.type.kind == TypeKind::Ref || p.type.kind == TypeKind::Box) {
            if (!p.type.inner) {
                error("解引用缺少内部类型");
                return {neverType(), ""};
            }
            IRValue v = load(p);
            p = {*p.type.inner, v.operand};
        }
        return p;
    }

    IRValue IRGenerator::coerce(IRValue v, const SemType& target) {
        if (sameType(v.type, target) || v.type.kind == TypeKind::Never) return v;
        if (!canCoerce(v.type, target)) {
            error("不能调整类型 " + typeName(v.type) + " 到 " + typeName(target));
            return {neverType(), ""};
        }
        if (v.type.kind == TypeKind::Ref && target.kind == TypeKind::Ref && v.type.inner && target.inner) {
            SemType inner = *v.type.inner;
            while (!sameType(inner, *target.inner)) {
                if ((inner.kind != TypeKind::Ref && inner.kind != TypeKind::Box) || !inner.inner) {
                    error("引用调整缺少可解引用层");
                    return {neverType(), ""};
                }
                v.operand = assign("load ptr, ptr " + v.operand);
                inner = *inner.inner;
            }
            return {target, v.operand};
        }
        error("缺少类型调整实现");
        return {neverType(), ""};
    }

    std::string IRGenerator::truth(const IRValue& v) {
        return assign("icmp ne i8 " + v.operand + ", 0");
    }

    IRValue IRGenerator::sizeOf(const SemType& type) {
        IRValue end = value("getelementptr " + llvmType(type) + ", ptr null, i32 1", pointerType());
        return value("ptrtoint ptr " + end.operand + " to i32", usizeType());
    }

    IRPlace IRGenerator::field(const IRPlace& p, int index, const SemType& type) {
        IRValue addr = value("getelementptr " + llvmType(p.type) + ", ptr " + p.address +
                             ", i32 0, i32 " + std::to_string(index), pointerType());
        return {type, addr.operand};
    }

    IRPlace IRGenerator::element(const IRPlace& p, const IRValue& index) {
        if (!p.type.inner) {
            error("索引缺少元素类型");
            return {neverType(), ""};
        }
        if (p.type.kind == TypeKind::Array) {
            IRValue addr = value("getelementptr " + llvmType(p.type) + ", ptr " + p.address +
                                 ", i32 0, i32 " + index.operand, pointerType());
            return {*p.type.inner, addr.operand};
        }
        if (p.type.kind == TypeKind::Vec) {
            IRValue data = load(field(p, 0, pointerType()));
            IRValue addr = value("getelementptr " + llvmType(*p.type.inner) + ", ptr " + data.operand +
                                 ", i32 " + index.operand, pointerType());
            return {*p.type.inner, addr.operand};
        }
        error("只能索引 Array 或 Vec");
        return {neverType(), ""};
    }

    int IRGenerator::fieldIndex(const SemType& type, const std::string& name) {
        if (type.kind != TypeKind::Struct || !type.structDef) {
            error("字段访问的基础类型不是结构体");
            return -1;
        }

        for (std::size_t i = 0; i < type.structDef->fields.size(); ++i) {
            if (type.structDef->fields[i].name == name)
                return static_cast<int>(i);
        }

        error("不存在的字段: " + name);
        return -1;
    }

    SemType IRGenerator::fieldType(const SemType& type, int index) {
        if (type.kind != TypeKind::Struct || !type.structDef ||
            index < 0 || static_cast<std::size_t>(index) >= type.structDef->fields.size() ||
            !type.structDef->fields[index].type) {
            error("无效的结构体字段");
            return neverType();
        }

        const SemType* result = semantic_->resolvedType(*type.structDef->fields[index].type);

        if (!result) {
            error("字段缺少类型记录");
            return neverType();
        }

        return *result;
    }

    IRValue IRGenerator::extract(const IRValue& v, int index, const SemType& type) {
        return value("extractvalue " + llvmType(v.type) + " " + v.operand + ", " + std::to_string(index), type);
    }

    IRValue IRGenerator::insert(const IRValue& v, int index, const IRValue& member) {
        return value("insertvalue " + llvmType(v.type) + " " + v.operand + ", " +
                     llvmType(member.type) + " " + member.operand + ", " + std::to_string(index), v.type);
    }

    std::string IRGenerator::pathKey(const Path& path) {
        if (path.empty() || path.size() > 2) {
            error("不支持的路径");
            return "";
        }

        std::string key = path.front().name;

        if (path.size() == 2) {
            if (key == "Self") {
                if (selfType_.kind != TypeKind::Struct || !selfType_.structDef) {
                    error("Self 不在 impl 内");
                    return "";
                }
                key = selfType_.structDef->name;
            }
            key += "::" + path.back().name;
        }
        return key;
    }

    SemType IRGenerator::parameterType(const FunctionItem& function, std::size_t i) {
        if (i >= function.parameters.size()) {
            error("参数索引越界");
            return neverType();
        }

        const auto& p = function.parameters[i];

        if (p.isSelf) {
            auto it = structures_.find(&function);
            if (it == structures_.end()) {
                error("self 缺少所属结构体");
                return neverType();
            }

            SemType t = it->second;
            if (!p.isReference) return t;

            SemType ref;
            ref.kind = TypeKind::Ref;
            ref.isMutable = p.isMutable;
            ref.inner = std::make_shared<SemType>(t);

            return ref;
        }

        const SemType* t = nullptr;
        if (p.type) t = semantic_->resolvedType(*p.type);

        if (!t) {
            error("参数缺少语义类型");
            return neverType();
        }
        return *t;
    }

    IRValue IRGenerator::emitInvoke(const FunctionItem& function, const std::vector<IRValue>& args) {
        if (failed_ || builder_.isTerminated()) {
            return {neverType(), ""};
        }

        auto name = names_.find(&function);

        if (name == names_.end() || args.size() != function.parameters.size()) {
            error("调用目标不存在或参数数量错误");
            return {neverType(), ""};
        }

        std::string arguments;

        for (std::size_t i = 0; i < args.size(); ++i) {
            SemType t = parameterType(function, i);
            if (failed_) return {neverType(), ""};
            IRValue a = coerce(args[i], t);
            if (failed_ || a.operand.empty()) {
                return {neverType(), ""};
            }
            if (i) arguments += ", ";
            arguments += llvmType(t) + " " + a.operand;
        }

        SemType t = unitType();
        if (function.resultType) {
            const SemType* ret = semantic_->resolvedType(*function.resultType);
            if (!ret) {
                error("调用缺少返回类型");
                return {neverType(), ""};
            }
            t = *ret;
        }

        std::string ret = llvmType(t);
        if (t.kind == TypeKind::Unit) ret = "void";

        if (ret.empty()) {
            error("无效的调用返回类型");
            return {neverType(), ""};
        }

        std::string code = "call " + ret + " " + name->second + "(" + arguments + ")";

        if (t.kind == TypeKind::Unit) {
            builder_.emit(code);
            return {t, "zeroinitializer"};
        }

        return value(code, t);
    }

    IRValue IRGenerator::emitVector(const std::string& method, IRPlace place, const std::vector<IRValue>& args) {
        if (place.type.kind != TypeKind::Vec || !place.type.inner || place.address.empty()) {
            error("Vec 操作缺少有效的容器位置或元素类型");
            return {neverType(), ""};
        }

        SemType item = *place.type.inner;

        // len / is_empty
        if (method == "len" || method == "is_empty") {
            if (!args.empty()) {
                error("Vec 查询方法不接受显式参数");
                return {neverType(), ""};
            }

            IRPlace lengthSlot = field(place, 1, usizeType());
            IRValue length = load(lengthSlot);

            if (failed_) return {neverType(), ""};

            if (method == "len") return length;

            std::string compared = assign("icmp eq i32 " + length.operand + ", 0");

            return value("zext i1 " + compared + " to i8", boolType());
        }

        IRPlace dataSlot = field(place, 0, pointerType());
        IRPlace lengthSlot = field(place, 1, usizeType());
        IRPlace capacitySlot = field(place, 2, usizeType());

        IRValue length = load(lengthSlot);
        if (failed_) return {neverType(), ""};

        // push
        if (method == "push") {
            if (args.size() != 1) {
                error("Vec::push 需要一个元素参数");
                return {neverType(), ""};
            }

            IRValue member = coerce(args[0], item);
            if (failed_) return {neverType(), ""};

            IRValue capacity = load(capacitySlot);
            if (failed_) return {neverType(), ""};

            std::string full = assign("icmp eq i32 " + length.operand + ", " + capacity.operand);

            std::string grow = builder_.newLabel("grow");
            std::string ready = builder_.newLabel("ready");

            builder_.endBlock("br i1 " + full + ", label %" + grow + ", label %" + ready);

            builder_.beginBlock(grow);

            std::string empty = assign("icmp eq i32 " + capacity.operand + ", 0");

            IRValue doubled = value("mul i32 " + capacity.operand + ", 2", usizeType());

            IRValue next = value("select i1 " + empty + ", i32 4, i32 " + doubled.operand, usizeType());

            IRValue itemSize = sizeOf(item);
            if (failed_) return {neverType(), ""};

            IRValue bytes = value("mul i32 " + next.operand + ", " + itemSize.operand, usizeType());

            IRValue old = load(dataSlot);
            if (failed_) return {neverType(), ""};

            IRValue data = value("call ptr @realloc(ptr " + old.operand + ", i32 " + bytes.operand + ")",
                                 pointerType());

            store(dataSlot, data);
            store(capacitySlot, next);

            if (failed_) return {neverType(), ""};

            builder_.endBlock("br label %" + ready);
            builder_.beginBlock(ready);

            store(element(place, length), member);
            if (failed_) return {neverType(), ""};

            IRValue nextLength = value("add i32 " + length.operand + ", 1", usizeType());

            store(lengthSlot, nextLength);
            if (failed_) return {neverType(), ""};

            return {unitType(), "zeroinitializer"};
        }

        // remove
        if (method == "remove") {
            if (args.size() != 1) {
                error("Vec::remove 需要一个索引参数");
                return {neverType(), ""};
            }

            IRValue index = coerce(args[0], usizeType());
            if (failed_) return {neverType(), ""};

            IRValue result = load(element(place, index));
            if (failed_) return {neverType(), ""};

            IRValue following = value("add i32 " + index.operand + ", 1", usizeType());

            IRValue count = value("sub i32 " + length.operand + ", " +
                                  following.operand, usizeType());

            IRValue itemSize = sizeOf(item);
            if (failed_) return {neverType(), ""};

            IRValue bytes = value("mul i32 " + count.operand + ", " +
                                  itemSize.operand, usizeType());

            IRPlace destination = element(place, index);
            IRPlace source = element(place, following);

            value("call ptr @memmove(ptr " + destination.address + ", ptr " + source.address + ", i32 " + bytes.operand
                  + ")", pointerType());

            IRValue nextLength = value("sub i32 " + length.operand + ", 1", usizeType());

            store(lengthSlot, nextLength);
            if (failed_) return {neverType(), ""};

            return result;
        }

        error("不支持的 Vec 方法: " + method);
        return {neverType(), ""};
    }

    IRValue IRGenerator::emitMethod(const MethodCallExpr& call) {
        IRPlace receiver = emitPlace(*call.receiver);

        if (failed_ || builder_.isTerminated())
            return {neverType(), ""};
        if (call.method == "clone") {
            IRValue fallback{neverType(), ""};

            while (true) {
                if (receiver.type.kind == TypeKind::Ref && receiver.type.inner) {
                    IRValue ptr = load(receiver);

                    if (failed_)
                        return {neverType(), ""};

                    if (!receiver.type.isMutable)
                        fallback = ptr;

                    receiver = {*receiver.type.inner, ptr.operand};
                    continue;
                }

                if (receiver.type.kind == TypeKind::Struct && receiver.type.structDef) {
                    std::string key =
                        receiver.type.structDef->name + "::clone";

                    if (functions_.find(key) != functions_.end())
                        break;
                }

                if (supportsClone(receiver.type)) {
                    if (!call.args.empty()) {
                        error("派生 clone 不接受额外参数");
                        return {neverType(), ""};
                    }

                    return clone(load(receiver));
                }

                if (receiver.type.kind == TypeKind::Box && receiver.type.inner) {
                    IRValue ptr = load(receiver);

                    if (failed_)
                        return {neverType(), ""};

                    receiver = {*receiver.type.inner, ptr.operand};
                    continue;
                }

                if (fallback.type.kind == TypeKind::Ref &&
                    call.args.empty())
                    return fallback;

                error("未找到可用的 clone");
                return {neverType(), ""};
            }
        }
        receiver = dereference(receiver);
        if (failed_) return {neverType(), ""};

        // Array::len
        if (receiver.type.kind == TypeKind::Array &&
            call.method == "len") {
            if (!call.args.empty()) {
                error("数组 len 不接受参数");
                return {neverType(), ""};
            }

            return {
                usizeType(),
                std::to_string(receiver.type.arrayLength)
            };
        }

        // Vec methods
        if (receiver.type.kind == TypeKind::Vec) {
            std::vector<IRValue> args;

            if (call.method == "push") {
                if (call.args.size() != 1 || !receiver.type.inner) {
                    error("Vec::push 参数数量或元素类型错误");
                    return {neverType(), ""};
                }

                args.push_back(
                    emitExpr(*call.args[0], receiver.type.inner.get())
                );
            }
            else if (call.method == "remove") {
                if (call.args.size() != 1) {
                    error("Vec::remove 需要一个索引参数");
                    return {neverType(), ""};
                }

                SemType indexType = usizeType();
                args.push_back(emitExpr(*call.args[0], &indexType));
            }
            else if (call.method != "len" &&
                call.method != "is_empty") {
                error("不支持的 Vec 方法: " + call.method);
                return {neverType(), ""};
            }

            if (failed_ || builder_.isTerminated())
                return {neverType(), ""};

            return emitVector(call.method, receiver, args);
        }

        // Struct methods
        if (receiver.type.kind != TypeKind::Struct ||
            !receiver.type.structDef) {
            error("暂不支持此接收者的方法调用");
            return {neverType(), ""};
        }

        std::string key =
            receiver.type.structDef->name + "::" + call.method;

        auto function = functions_.find(key);

        if (function == functions_.end()) {
            error("未找到方法 " + key);
            return {neverType(), ""};
        }

        const FunctionItem& target = *function->second;

        if (target.parameters.empty() ||
            !target.parameters.front().isSelf ||
            target.parameters.size() != call.args.size() + 1) {
            error("方法 self 或参数数量错误");
            return {neverType(), ""};
        }

        SemType self = parameterType(target, 0);
        if (failed_) return {neverType(), ""};

        std::vector<IRValue> args;

        if (self.kind == TypeKind::Ref)
            args.push_back({self, receiver.address});
        else
            args.push_back(load(receiver));

        if (failed_) return {neverType(), ""};

        for (std::size_t i = 0; i < call.args.size(); ++i) {
            SemType expected = parameterType(target, i + 1);
            if (failed_) return {neverType(), ""};

            args.push_back(emitExpr(*call.args[i], &expected));

            if (failed_ || builder_.isTerminated())
                return {neverType(), ""};
        }

        return emitInvoke(target, args);
    }

    bool IRGenerator::supportsClone(const SemType& type) {
        if (isInteger(type) || type.kind == TypeKind::Bool || type.kind == TypeKind::Unit)
            return true;

        if (type.kind == TypeKind::Ref)return !type.isMutable;

        if (type.kind == TypeKind::Box || type.kind == TypeKind::Vec || type.kind == TypeKind::Array)
            return type.inner && supportsClone(*type.inner);

        if (type.kind == TypeKind::Struct && type.structDef) {
            for (const auto& attr : type.structDef->attributes) {
                if (attr == "Clone")
                    return true;
            }
        }

        return false;
    }

    IRValue IRGenerator::clone(const IRValue& source) {
        if (failed_ || builder_.isTerminated())return {neverType(), ""};

        const SemType& type = source.type;

        if (isInteger(type) || type.kind == TypeKind::Bool || type.kind == TypeKind::Unit || type.kind == TypeKind::Ref)
            return source;

        std::size_t index = 0;

        while (index < clones_.size() && !sameType(clones_[index], type))
            ++index;

        if (index == clones_.size())
            clones_.push_back(type);

        std::string text = llvmType(type);

        return value("call " + text + " @rx.clone." + std::to_string(index) + "(" + text + " " + source.operand + ")",
                     type);
    }

    IRValue IRGenerator::equal(const IRValue& first, const IRValue& second) {
        if (failed_ || builder_.isTerminated())
            return {neverType(), ""};

        const SemType& type = first.type;

        if (!sameType(type, second.type)) {
            error("相等比较类型不一致");
            return {neverType(), ""};
        }

        if (type.kind == TypeKind::Unit)
            return {boolType(), "1"};

        std::string text = llvmType(type);

        if (isInteger(type) || type.kind == TypeKind::Bool) {
            std::string test = assign("icmp eq " + text + " " + first.operand + ", " + second.operand);
            return value("zext i1 " + test + " to i8", boolType());
        }

        std::size_t index = 0;

        while (index < equals_.size() && !sameType(equals_[index], type))
            ++index;

        if (index == equals_.size())
            equals_.push_back(type);

        return value(
            "call i8 @rx.equal." + std::to_string(index) + "(" + text + " " + first.operand + ", " + text + " " + second
            .operand + ")", boolType());
    }

    void IRGenerator::emitClone(std::size_t index) {
        SemType type = clones_[index];
        std::string text = llvmType(type);

        builder_.beginFunction("define " + text + " @rx.clone." + std::to_string(index) + "(" + text + " %source)");

        IRValue source{type, "%source"};
        IRValue result = source;

        if (type.kind == TypeKind::Box && type.inner) {
            IRValue copied = clone(load({*type.inner, source.operand}));

            if (failed_) return;

            IRValue bytes = sizeOf(*type.inner);

            std::string zero = assign("icmp eq i32 " + bytes.operand + ", 0");

            IRValue count = value("select i1 " + zero + ", i32 1, i32 " + bytes.operand, usizeType());

            IRValue ptr = value("call ptr @malloc(i32 " + count.operand + ")", pointerType());

            store({*type.inner, ptr.operand}, copied);

            result = {type, ptr.operand};
        }
        else if (type.kind == TypeKind::Struct && type.structDef) {
            result = {type, "zeroinitializer"};

            for (std::size_t i = 0;
                 i < type.structDef->fields.size(); ++i) {
                SemType member = fieldType(type, static_cast<int>(i));

                if (failed_) return;

                IRValue copied = clone(extract(source, static_cast<int>(i), member));

                if (failed_) return;

                result = insert(
                    result, static_cast<int>(i), copied
                );
            }
        }
        else if ((type.kind == TypeKind::Array || type.kind == TypeKind::Vec) && type.inner) {
            IRPlace input = spill(source);
            IRPlace output = temporary(type);

            IRValue length{usizeType(), std::to_string(type.arrayLength)};

            if (type.kind == TypeKind::Vec) {
                length = load(field(input, 1, usizeType()));

                IRValue width = sizeOf(*type.inner);

                IRValue bytes = value("mul i32 " + length.operand + ", " + width.operand, usizeType());

                std::string zero = assign("icmp eq i32 " + bytes.operand + ", 0");

                IRValue count = value("select i1 " + zero + ", i32 1, i32 " + bytes.operand, usizeType());

                IRValue data = value("call ptr @malloc(i32 " + count.operand + ")", pointerType());

                store(field(output, 0, pointerType()), data);
                store(field(output, 1, usizeType()), length);
                store(field(output, 2, usizeType()), length);
            }

            IRPlace counter = spill({usizeType(), "0"});

            std::string test = builder_.newLabel("clone.test");
            std::string body = builder_.newLabel("clone.body");
            std::string end = builder_.newLabel("clone.end");

            builder_.endBlock("br label %" + test);
            builder_.beginBlock(test);

            IRValue i = load(counter);

            std::string more = assign("icmp ult i32 " + i.operand + ", " + length.operand);

            builder_.endBlock("br i1 " + more + ", label %" + body + ", label %" + end);

            builder_.beginBlock(body);

            IRValue copied = clone(load(element(input, i)));

            if (failed_) return;

            store(element(output, i), copied);

            store(counter, value("add i32 " + i.operand + ", 1", usizeType()));

            builder_.endBlock("br label %" + test);
            builder_.beginBlock(end);

            result = load(output);
        }
        else {
            error("无法生成该类型的 clone");
            return;
        }

        if (failed_) return;

        builder_.endBlock("ret " + text + " " + result.operand);

        builder_.finishFunction(*output_);
    }

    void IRGenerator::emitEqual(std::size_t index) {
        SemType type = equals_[index];
        std::string text = llvmType(type);

        builder_.beginFunction("define i8 @rx.equal." + std::to_string(index) +
            "(" + text + " %first, " + text + " %second)");

        IRValue first{type, "%first"};
        IRValue second{type, "%second"};
        IRValue result{boolType(), "1"};

        if ((type.kind == TypeKind::Ref || type.kind == TypeKind::Box) && type.inner) {
            IRValue a = load({*type.inner, first.operand});
            IRValue b = load({*type.inner, second.operand});

            result = equal(a, b);
        }
        else if (type.kind == TypeKind::Struct && type.structDef) {
            for (std::size_t i = 0; i < type.structDef->fields.size(); ++i) {
                SemType member = fieldType(type, static_cast<int>(i));
                if (failed_) return;

                IRValue a = extract(first, static_cast<int>(i), member);
                IRValue b = extract(second, static_cast<int>(i), member);

                IRValue same = equal(a, b);
                if (failed_) return;

                result = value("and i8 " + result.operand + ", " + same.operand, boolType());
            }
        }
        else if ((type.kind == TypeKind::Array || type.kind == TypeKind::Vec) && type.inner) {
            IRPlace a = spill(first);
            IRPlace b = spill(second);
            IRPlace counter = spill({usizeType(), "0"});

            std::string test = builder_.newLabel("equal.test");
            std::string body = builder_.newLabel("equal.body");
            std::string next = builder_.newLabel("equal.next");
            std::string fail = builder_.newLabel("equal.fail");
            std::string end = builder_.newLabel("equal.end");

            IRValue length{usizeType(), std::to_string(type.arrayLength)};

            if (type.kind == TypeKind::Vec) {
                length = load(field(a, 1, usizeType()));
                IRValue other = load(field(b, 1, usizeType()));

                std::string sameLength = assign("icmp eq i32 " + length.operand + ", " + other.operand);

                builder_.endBlock("br i1 " + sameLength + ", label %" + test + ", label %" + fail);
            }
            else {
                builder_.endBlock("br label %" + test);
            }

            builder_.beginBlock(test);

            IRValue i = load(counter);
            std::string more = assign("icmp ult i32 " + i.operand + ", " + length.operand);

            builder_.endBlock("br i1 " + more + ", label %" + body + ", label %" + end);

            builder_.beginBlock(body);

            IRValue left = load(element(a, i));
            IRValue right = load(element(b, i));
            IRValue same = equal(left, right);

            if (failed_) return;

            builder_.endBlock("br i1 " + truth(same) + ", label %" + next + ", label %" + fail);

            builder_.beginBlock(next);

            store(counter, value("add i32 " + i.operand + ", 1", usizeType()));

            builder_.endBlock("br label %" + test);

            builder_.beginBlock(fail);
            builder_.endBlock("ret i8 0");

            builder_.beginBlock(end);
        }
        else {
            error("无法生成该类型的相等比较");
            return;
        }

        if (failed_) return;

        builder_.endBlock("ret i8 " + result.operand);
        builder_.finishFunction(*output_);
    }
}
