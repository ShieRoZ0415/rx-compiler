#pragma once

#include <istream>
#include <ostream>
#include <string>
#include <unordered_map>
#include <vector>

namespace rx {
    class CodeGenerator {
    public:
        bool run(std::istream& input, std::ostream& output);

    private:
        std::ostream* output_ = nullptr;
        std::unordered_map<std::string, int> slots_; // 记录每个 IR 临时变量所在的栈偏移
        std::unordered_map<std::string, int> objects_; // 记录 alloca 实际分配的对象所在的栈偏移
        int frame_ = 0; // 当前函数的栈帧大小
        int edge_ = 0; // 为当前函数内新增的辅助跳转标签编号
        std::string function_;
        struct Type {
            std::string name;
            int count = 0;
            std::vector<Type> items;
        }; // LLVM IR 的类型结构

        struct Layout {
            int size = 0, align = 1;
            std::vector<int> offsets;
        };
        std::unordered_map<std::string, Type> types_;

        int retSlot_ = -1;

        bool aggregate(const Type& type);
        int fieldOffset(Type& type, int index);
        void address(int offset, const std::string& reg);
        void copyBytes(const Layout& info, bool clear = false);
        void putAggregate(const Type& type, const std::string& value);

        void emitLoad(const std::vector<std::string>& w, const std::string& dst);
        void emitStore(const std::vector<std::string>& w);
        void emitExtract(const std::vector<std::string>& w, const std::string& dst);
        void emitInsert(const std::vector<std::string>& w, const std::string& dst);

        Type readType(const std::vector<std::string>& w, std::size_t& i);
        Layout layout(const Type& type);
        void emitGep(const std::vector<std::string>& w);
        void addIndex(const std::string& index, int size);

        std::string label(const std::string& name);
        void narrow(const std::string& type, const std::string& reg, bool sign = false);

        void emit(const std::string& instruction);
        void memory(const std::string& op, const std::string& reg, int offset);
        void operand(const std::string& value, const std::string& reg);
        void emitGlobal(const std::string& line);
        void emitFunction(const std::string& header, const std::vector<std::string>& body);
        void emitInstruction(const std::string& line);

        int outgoingSize(const std::vector<std::string>& body);
    };
}