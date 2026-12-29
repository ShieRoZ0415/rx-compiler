#include "codegen.h"
#include <iostream>
#include <sstream>
#include <stdexcept>
#include <algorithm>

namespace rx
{
    static std::vector<std::string> split(const std::string& line) {
        std::string text;
        for (char c : line) {
            if (c == ',' || c == '(' || c == ')') text += ' ';
            else if (c == '[' || c == ']' || c == '{' || c == '}') {
                text += ' ';
                text += c;
                text += ' ';
            }
            else text += c;
        }

        std::istringstream in(text);
        std::vector<std::string> words;
        for (std::string word; in >> word;) words.push_back(word);
        return words;
    }

    static int sizeOfScalar(const std::string& type) {
        if (type == "i32" || type == "ptr") return 4;
        if (type == "i8" || type == "i1") return 1;
        throw std::runtime_error("暂不支持类型 " + type);
    }

    static int alignTo(int n, int align) {
        return (n + align - 1) / align * align;
    }

    CodeGenerator::Type CodeGenerator::readType(const std::vector<std::string>& w, std::size_t& i) {
        Type type;
        type.name = w.at(i++);

        if (type.name == "[") {
            type.count = std::stoi(w.at(i++));
            if (type.count < 0 || w.at(i++) != "x") throw std::runtime_error("非法数组类型");
            type.items.push_back(readType(w, i));
            if (w.at(i++) != "]") throw std::runtime_error("数组类型缺少 ]");
        }
        else if (type.name == "{") {
            while (w.at(i) != "}") type.items.push_back(readType(w, i));
            ++i;
        }
        else if (type.name[0] != '%' && type.name != "void") sizeOfScalar(type.name);
        return type;
    }

    CodeGenerator::Layout CodeGenerator::layout(const Type& type) {
        if (type.name[0] == '%') {
            auto it = types_.find(type.name);
            if (it == types_.end()) throw std::runtime_error("未知类型 " + type.name);
            return layout(it->second);
        }

        if (type.name == "[") {
            Layout elem = layout(type.items.at(0));
            return {elem.size * type.count, elem.align, {}};
        }

        if (type.name == "{") {
            Layout result;
            for (const auto& field : type.items) {
                Layout info = layout(field);
                result.size = alignTo(result.size, info.align);
                result.offsets.push_back(result.size);
                result.size += info.size;
                result.align = std::max(result.align, info.align);
            }
            result.size = alignTo(result.size, result.align);
            return result;
        }

        int size = sizeOfScalar(type.name);
        return {size, size, {}};
    }

    static bool zeroValue(const std::string& v) {
        return v == "zeroinitializer" || v == "undef" || v == "poison";
    }

    bool CodeGenerator::aggregate(const Type& type) {
        return type.name == "[" || type.name == "{" || type.name[0] == '%';
    }

    int CodeGenerator::fieldOffset(Type& type, int index) {
        Type actual = type;
        if (actual.name[0] == '%') actual = types_.at(actual.name);
        if (index < 0) throw std::runtime_error("字段索引为负");

        if (actual.name == "[") {
            if (index >= actual.count) throw std::runtime_error("数组索引越界");
            type = actual.items.at(0);
            return index * layout(type).size;
        }
        if (actual.name == "{") {
            int off = layout(actual).offsets.at(index);
            type = actual.items.at(index);
            return off;
        }

        throw std::runtime_error("不能索引标量值");
    }

    void CodeGenerator::address(int offset, const std::string& reg) {
        if (offset >= -2048 && offset <= 2047) emit("addi " + reg + ", sp, " + std::to_string(offset));
        else {
            emit("li " + reg + ", " + std::to_string(offset));
            emit("add " + reg + ", sp, " + reg);
        }
    }

    void CodeGenerator::copyBytes(const Layout& info, bool clear) {
        if (info.size == 0) return;

        int unit = info.align >= 4 && info.size % 4 == 0 ? 4 : 1;
        std::string ld = unit == 4 ? "lw" : "lbu";
        std::string st = unit == 4 ? "sw" : "sb";
        std::string reg = clear ? "zero" : "t3";

        if (info.size <= 32) {
            for (int off = 0; off < info.size; off += unit) {
                if (!clear) emit(ld + " t3, " + std::to_string(off) + "(t1)");
                emit(st + " " + reg + ", " + std::to_string(off) + "(t0)");
            }
            return;
        }

        std::string loop = ".Lrx." + function_ + ".edge." + std::to_string(edge_++);
        emit("mv t4, t0");
        if (!clear) emit("mv t5, t1");
        emit("li t2, " + std::to_string(info.size / unit));

        *output_ << loop << ":\n";
        if (!clear) emit(ld + " t3, 0(t5)");
        emit(st + " " + reg + ", 0(t4)");
        emit("addi t4, t4, " + std::to_string(unit));
        if (!clear) emit("addi t5, t5, " + std::to_string(unit));
        emit("addi t2, t2, -1");
        emit("bne t2, zero, " + loop);
    }

    void CodeGenerator::putAggregate(const Type& type, const std::string& value) {
        if (zeroValue(value)) copyBytes(layout(type), true);
        else {
            address(slots_.at(value), "t1");
            copyBytes(layout(type));
        }
    }

    void CodeGenerator::emitLoad(const std::vector<std::string>& w, const std::string& dst) {
        std::size_t i = 1;
        Type type = readType(w, i);
        if (w.at(i++) != "ptr") throw std::runtime_error("load 缺少指针");
        const std::string& ptr = w.at(i);

        if (aggregate(type)) {
            address(slots_.at(dst), "t0");
            operand(ptr, "t1");
            copyBytes(layout(type));
        }
        else {
            operand(ptr, "t0");
            emit(std::string(sizeOfScalar(type.name) == 1 ? "lbu" : "lw") + " t0, 0(t0)");
            memory("sw", "t0", slots_.at(dst));
        }
    }

    void CodeGenerator::emitStore(const std::vector<std::string>& w) {
        std::size_t i = 1;
        Type type = readType(w, i);
        const std::string& val = w.at(i++);
        if (w.at(i++) != "ptr") throw std::runtime_error("store 缺少指针");
        const std::string& ptr = w.at(i);

        if (aggregate(type)) {
            operand(ptr, "t0");
            putAggregate(type, val);
        }
        else {
            operand(val, "t0");
            operand(ptr, "t1");
            emit(std::string(sizeOfScalar(type.name) == 1 ? "sb" : "sw") + " t0, 0(t1)");
        }
    }

    void CodeGenerator::emitExtract(const std::vector<std::string>& w, const std::string& dst) {
        std::size_t i = 1;
        Type type = readType(w, i);
        const std::string& src = w.at(i++);
        int off = 0;

        for (; i < w.size(); ++i) off += fieldOffset(type, std::stoi(w[i]));

        if (aggregate(type)) {
            address(slots_.at(dst), "t0");
            if (zeroValue(src)) copyBytes(layout(type), true);
            else {
                address(slots_.at(src) + off, "t1");
                copyBytes(layout(type));
            }
        }
        else {
            if (zeroValue(src)) emit("li t0, 0");
            else memory(sizeOfScalar(type.name) == 1 ? "lbu" : "lw", "t0", slots_.at(src) + off);
            memory("sw", "t0", slots_.at(dst));
        }
    }

    void CodeGenerator::emitInsert(const std::vector<std::string>& w, const std::string& dst) {
        std::size_t i = 1;
        Type type = readType(w, i);
        const std::string& src = w.at(i++);
        Type valueType = readType(w, i);
        const std::string& val = w.at(i++);

        Type selected = type;
        int off = 0;
        for (; i < w.size(); ++i) off += fieldOffset(selected, std::stoi(w[i]));

        address(slots_.at(dst), "t0");
        putAggregate(type, src);

        address(slots_.at(dst) + off, "t0");
        if (aggregate(valueType)) putAggregate(valueType, val);
        else {
            operand(val, "t1");
            emit(std::string(sizeOfScalar(valueType.name) == 1 ? "sb" : "sw") + " t1, 0(t0)");
        }
    }

    void CodeGenerator::emit(const std::string& instruction) {
        *output_ << "    " << instruction << '\n';
    }

    // 生成针对栈空间的读写指令
    void CodeGenerator::memory(const std::string& op, const std::string& reg, int offset) {
        if (offset >= -2048 && offset <= 2047) {
            emit(op + " " + reg + ", " + std::to_string(offset) + "(sp)");
        }
        else {
            emit("li t6, " + std::to_string(offset));
            emit("add t6, sp, t6");
            emit(op + " " + reg + ", 0(t6)");
        }
    }

    // 将常量或 IR 临时变量加载到寄存器
    void CodeGenerator::operand(const std::string& v, const std::string& reg) {
        if (v[0] == '%') memory("lw", reg, slots_.at(v));
        else if (v[0] == '@') emit("la " + reg + ", " + v.substr(1));
        else if (v == "null" || v == "false" || v == "zeroinitializer") emit("li " + reg + ", 0");
        else if (v == "true") emit("li " + reg + ", 1");
        else {
            long long n = std::stoll(v);
            if (n > 2147483647LL) n -= 4294967296LL;
            emit("li " + reg + ", " + std::to_string(n));
        }
    }

    std::string CodeGenerator::label(const std::string& name) {
        return ".Lrx." + function_ + ".bb." + (name[0] == '%' ? name.substr(1) : name);
    }

    void CodeGenerator::narrow(const std::string& type, const std::string& reg, bool sign) {
        if (type != "i1" && type != "i8") return;
        int bits = type == "i1" ? 1 : 8;
        if (sign) {
            emit("slli " + reg + ", " + reg + ", " + std::to_string(32 - bits));
            emit("srai " + reg + ", " + reg + ", " + std::to_string(32 - bits));
        }
        else emit("andi " + reg + ", " + reg + ", " + std::to_string((1 << bits) - 1));
    }

    void CodeGenerator::emitGlobal(const std::string& line) {
        auto words = split(line);
        auto start = line.find("c\"");
        if (start == std::string::npos || line.back() != '"')
            throw std::runtime_error("不支持全局定义 " + line);

        *output_ << ".section .rodata\n" << words[0].substr(1) << ":\n";

        for (std::size_t i = start + 2; i + 1 < line.size(); ++i) {
            int byte = static_cast<unsigned char>(line[i]);
            if (line[i] == '\\') {
                byte = std::stoi(line.substr(i + 1, 2), nullptr, 16);
                i += 2;
            }
            emit(".byte " + std::to_string(byte));
        }
    }

    int CodeGenerator::outgoingSize(const std::vector<std::string>& body) {
        int size = 0;
        for (const auto& line : body) {
            auto w = split(line);
            std::size_t i = w.size() >= 3 && w[1] == "=" ? 2 : 0;
            if (i >= w.size() || w[i] != "call") continue;
            ++i;

            Type ret = readType(w, i);
            int count = aggregate(ret) ? 1 : 0;

            while (i < w.size() && w[i][0] != '@') ++i;
            if (i == w.size()) throw std::runtime_error("只支持直接函数调用");
            ++i;

            while (i < w.size()) {
                readType(w, i);
                w.at(i++);
                ++count;
            }

            size = std::max(size, std::max(0, count - 8) * 4);
        }
        return size;
    }

    void CodeGenerator::emitFunction(const std::string& header, const std::vector<std::string>& body) {
        auto h = split(header);
        std::size_t i = 1;
        Type ret = readType(h, i);
        std::string name = h.at(i++).substr(1);

        slots_.clear();
        objects_.clear();
        int offset = outgoingSize(body);
        retSlot_ = -1;

        if (aggregate(ret)) {
            retSlot_ = offset;
            offset += 4;
        }

        auto reserve = [&](const std::string& name, const Type& type)
        {
            offset = alignTo(offset, 4);
            slots_[name] = offset;
            offset += aggregate(type) ? std::max(1, layout(type).size) : 4;
        };

        std::vector<std::string> params;
        std::vector<Type> paramTypes;

        while (h.at(i) != "{") {
            Type type = readType(h, i);
            std::string param = h.at(i++);
            params.push_back(param);
            paramTypes.push_back(type);
            reserve(param, type);
        }

        for (const auto& line : body) {
            auto w = split(line);
            if (w.size() < 3 || w[1] != "=") continue;

            Type result;
            result.name = "i32";

            if (w[2] == "load" || w[2] == "call" || w[2] == "insertvalue" || w[2] == "extractvalue") {
                std::size_t j = 3;
                result = readType(w, j);
                if (w[2] == "extractvalue") {
                    ++j;
                    for (; j < w.size(); ++j) fieldOffset(result, std::stoi(w[j]));
                }
            }

            reserve(w[0], result);

            if (w[2] == "alloca") {
                std::size_t j = 3;
                Layout info = layout(readType(w, j));
                offset = alignTo(offset, info.align);
                objects_[w[0]] = offset;
                offset += std::max(1, info.size);
            }
        }

        frame_ = alignTo(offset + 4, 16);
        function_ = name;
        edge_ = 0;

        *output_ << ".text\n.globl " << name << '\n' << name << ":\n";
        emit("li t6, " + std::to_string(frame_));
        emit("sub sp, sp, t6");
        memory("sw", "ra", frame_ - 4);

        if (retSlot_ >= 0) memory("sw", "a0", retSlot_);

        int arg = retSlot_ >= 0 ? 1 : 0;
        for (std::size_t k = 0; k < params.size(); ++k, ++arg) {
            if (arg < 8) emit("mv t1, a" + std::to_string(arg));
            else memory("lw", "t1", frame_ + (arg - 8) * 4);

            if (!aggregate(paramTypes[k])) {
                memory("sw", "t1", slots_.at(params[k]));
            } else {
                address(slots_.at(params[k]), "t0");

                std::string zero = ".Lrx." + function_ + ".edge." + std::to_string(edge_++);
                std::string end = ".Lrx." + function_ + ".edge." + std::to_string(edge_++);

                emit("beq t1, zero, " + zero);
                copyBytes(layout(paramTypes[k]));
                emit("j " + end);
                *output_ << zero << ":\n";
                copyBytes(layout(paramTypes[k]), true);
                *output_ << end << ":\n";
            }
        }

        for (const auto& line : body) {
            try {
                emitInstruction(line);
            }
            catch (const std::exception& e) {
                throw std::runtime_error(line + " : " + e.what());
            }
        }
    }

    void CodeGenerator::emitInstruction(const std::string& line) {
        auto w = split(line);
        if (w.empty()) return;
        if (w.size() == 1 && w[0].back() == ':') {
            *output_ << label(w[0].substr(0, w[0].size() - 1)) << ":\n";
            return;
        }

        std::string dst;
        if (w.size() >= 3 && w[1] == "=") {
            dst = w[0];
            w.erase(w.begin(), w.begin() + 2);
        }

        const std::string& op = w[0];

        if (op == "alloca") {
            emit("li t0, " + std::to_string(objects_.at(dst)));
            emit("add t0, sp, t0");
        }
        else if (op == "load") {
            emitLoad(w, dst);
            return;
        }
        else if (op == "store") {
            emitStore(w);
            return;
        }
        else if (op == "extractvalue") {
            emitExtract(w, dst);
            return;
        }
        else if (op == "insertvalue") {
            emitInsert(w, dst);
            return;
        }
        else if (op == "icmp") {
            const std::string& pred = w.at(1);
            const std::string& type = w.at(2);
            sizeOfScalar(type);
            operand(w.at(3), "t0");
            operand(w.at(4), "t1");
            bool sign = pred[0] == 's';
            narrow(type, "t0", sign);
            narrow(type, "t1", sign);
            std::string cmp = sign ? "slt" : "sltu";

            if (pred == "eq" || pred == "ne") {
                emit("xor t0, t0, t1");
                emit(pred == "eq" ? "sltiu t0, t0, 1" : "sltu t0, zero, t0");
            }
            else if (pred == "slt" || pred == "ult") emit(cmp + " t0, t0, t1");
            else if (pred == "sgt" || pred == "ugt") emit(cmp + " t0, t1, t0");
            else if (pred == "sle" || pred == "ule") {
                emit(cmp + " t0, t1, t0");
                emit("xori t0, t0, 1");
            }
            else if (pred == "sge" || pred == "uge") {
                emit(cmp + " t0, t0, t1");
                emit("xori t0, t0, 1");
            }
            else throw std::runtime_error("不支持比较 " + pred);
        }
        else if (op == "zext" || op == "sext" || op == "trunc") {
            sizeOfScalar(w.at(1));
            sizeOfScalar(w.at(4));
            operand(w.at(2), "t0");
            if (op != "trunc") narrow(w.at(1), "t0", op == "sext");
            narrow(w.at(4), "t0");
        }
        else if (op == "select") {
            const std::string& type = w.at(3);
            if (w.at(1) != "i1" || type != w.at(5))
                throw std::runtime_error("非法 select 指令");

            sizeOfScalar(type);
            operand(w.at(2), "t0");

            std::string no = ".Lrx." + function_ + ".edge." + std::to_string(edge_++);
            std::string end = ".Lrx." + function_ + ".edge." + std::to_string(edge_++);

            emit("beq t0, zero, " + no);
            operand(w.at(4), "t0");
            emit("j " + end);

            *output_ << no << ":\n";
            operand(w.at(6), "t0");

            *output_ << end << ":\n";
            narrow(type, "t0");
        }
        else if (op == "br") {
            if (w.at(1) == "label") emit("j " + label(w.at(2)));
            else {
                operand(w.at(2), "t0");
                std::string next = ".Lrx." + function_ + ".edge." + std::to_string(edge_++);
                emit("beq t0, zero, " + next);
                emit("j " + label(w.at(4)));
                *output_ << next << ":\n";
                emit("j " + label(w.at(6)));
            }
            return;
        }
        else if (op == "unreachable") {
            std::string trap = ".Lrx." + function_ + ".edge." + std::to_string(edge_++);
            *output_ << trap << ":\n";
            emit("j " + trap);
            return;
        }
        else if (op == "getelementptr") {
            emitGep(w);
        }
        else if (op == "ptrtoint" || op == "inttoptr") {
            if (op == "ptrtoint" && (w.at(1) != "ptr" || w.at(4) != "i32"))
                throw std::runtime_error("暂不支持此 ptrtoint");

            if (op == "inttoptr" && (w.at(1) != "i32" || w.at(4) != "ptr"))
                throw std::runtime_error("暂不支持此 inttoptr");

            operand(w.at(2), "t0");
        } else if (op == "call") {
            std::size_t i = 1;
            Type ret = readType(w, i);
            while (i < w.size() && w[i][0] != '@') ++i;
            if (i == w.size()) throw std::runtime_error("只支持直接函数调用");

            std::string name = w[i++].substr(1);
            int arg = 0;

            if (aggregate(ret)) {
                if (dst.empty()) throw std::runtime_error("聚合返回值需要目标栈槽");
                address(slots_.at(dst), "a0");
                ++arg;
            }

            while (i < w.size()) {
                Type type = readType(w, i);
                const std::string& val = w.at(i++);
                int pos = arg++;
                std::string reg = pos < 8 ? "a" + std::to_string(pos) : "t0";

                if (aggregate(type)) {
                    if (zeroValue(val)) emit("li " + reg + ", 0");
                    else address(slots_.at(val), reg);
                } else operand(val, reg);

                if (pos >= 8) memory("sw", reg, (pos - 8) * 4);
            }

            emit("call " + name);
            if (!dst.empty() && !aggregate(ret)) memory("sw", "a0", slots_.at(dst));
            return;
        }
        else if (op == "ret") {
            std::size_t i = 1;
            Type type = readType(w, i);

            if (aggregate(type)) {
                memory("lw", "t0", retSlot_);
                putAggregate(type, w.at(i));
            }
            else if (type.name != "void") operand(w.at(i), "a0");

            memory("lw", "ra", frame_ - 4);
            emit("li t6, " + std::to_string(frame_));
            emit("add sp, sp, t6");
            emit("ret");
            return;
        }
        else {
            static const std::unordered_map<std::string, std::string> binary = {
                {"add", "add"}, {"sub", "sub"}, {"mul", "mul"},
                {"sdiv", "div"}, {"udiv", "divu"}, {"srem", "rem"}, {"urem", "remu"},
                {"and", "and"}, {"or", "or"}, {"xor", "xor"},
                {"shl", "sll"}, {"ashr", "sra"}, {"lshr", "srl"}
            };

            auto found = binary.find(op);
            const std::string& type = w.at(1);
            bool bitwise = op == "and" || op == "or" || op == "xor";
            if (found == binary.end() || (type != "i32" && !(bitwise && (type == "i1" || type == "i8"))))
                throw std::runtime_error("暂不支持指令 " + line);
            operand(w.at(2), "t0");
            operand(w.at(3), "t1");
            emit(found->second + " t0, t0, t1");
            narrow(type, "t0");
        }

        memory("sw", "t0", slots_.at(dst));
    }

    void CodeGenerator::addIndex(const std::string& index, int size) {
        if (index == "0" || size == 0) return;
        operand(index, "t1");

        if (size != 1) {
            emit("li t2, " + std::to_string(size));
            emit("mul t1, t1, t2");
        }

        emit("add t0, t0, t1");
    }

    void CodeGenerator::emitGep(const std::vector<std::string>& w) {
        std::size_t i = 1;
        if (w.at(i) == "inbounds") ++i;

        Type type = readType(w, i);
        if (w.at(i++) != "ptr") throw std::runtime_error("GEP 缺少指针");
        operand(w.at(i++), "t0");

        bool first = true;
        while (i < w.size()) {
            if (w.at(i++) != "i32") throw std::runtime_error("暂不支持非 i32 GEP 索引");
            const std::string& index = w.at(i++);

            if (first) {
                addIndex(index, layout(type).size);
                first = false;
                continue;
            }

            Type actual = type;
            if (actual.name[0] == '%') actual = types_.at(actual.name);

            if (actual.name == "[") {
                type = actual.items.at(0);
                addIndex(index, layout(type).size);
            }
            else if (actual.name == "{") {
                int field = std::stoi(index);
                Layout info = layout(actual);
                int off = info.offsets.at(field);
                if (off != 0) {
                    emit("li t1, " + std::to_string(off));
                    emit("add t0, t0, t1");
                }
                type = actual.items.at(field);
            }
            else throw std::runtime_error("GEP 不能继续索引标量");
        }
    }

    bool CodeGenerator::run(std::istream& input, std::ostream& output) {
        std::ostringstream buffer;
        output_ = &buffer;
        types_.clear();

        std::string header, line;
        std::vector<std::string> body;

        try {
            while (std::getline(input, line)) {
                auto first = line.find_first_not_of(" \t\r");
                if (first == std::string::npos) continue;
                line = line.substr(first);

                if (!header.empty()) {
                    if (line == "}") {
                        emitFunction(header, body);
                        header.clear();
                        body.clear();
                    }
                    else body.push_back(line);
                }
                else if (line.rfind("define ", 0) == 0) header = line;
                else if (line[0] == '@') emitGlobal(line);
                else if (line.find(" = type ") != std::string::npos) {
                    auto w = split(line);
                    std::size_t i = 3;
                    types_[w.at(0)] = readType(w, i);
                }
                else if (line.rfind("declare ", 0) == 0) continue;
                else throw std::runtime_error("不支持的 IR 行 " + line);
            }

            if (!header.empty()) throw std::runtime_error("函数未闭合");

            output << buffer.str();
            output_ = nullptr;
            return static_cast<bool>(output);
        }
        catch (const std::exception& e) {
            std::cerr << "CodeGen error: " << e.what() << '\n';
            output_ = nullptr;
            return false;
        }
    }
}
