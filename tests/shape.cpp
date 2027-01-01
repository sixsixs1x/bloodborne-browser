#include <cstdio>
#include <fstream>
#include <iterator>
#include "core/cinnabar/wgsl_shape.h"

int main(int argc, char** argv) {
    std::ifstream in(argv[1], std::ios::binary);
    std::ofstream out(argv[2], std::ios::binary);
    for (size_t size; in >> size;) {
        in.get();
        std::string text(size, 0);
        in.read(text.data(), size);
        const std::string head = "fn shader_main() {\n", variable = "    var v";
        size_t from = text.find(head) + head.size();
        const size_t end = text.find("\n}\n", from) + 1;
        std::vector<std::string> lines;
        std::string result = text.substr(0, from);
        for (; text.compare(from, variable.size(), variable) == 0; from = text.find('\n', from) + 1) {
            lines.push_back(text.substr(from, text.find('\n', from) + 1 - from));
        }
        std::vector<bool> declared(lines.size());
        const std::string body = Shader::Backend::WGSL::Shape(std::string_view(text).substr(from, end - from), declared);
        for (size_t i = 0; i < lines.size(); i++) {
            result += declared[i] ? lines[i] : "";
        }
        result += body + text.substr(end);
        out << result.size() << '\n' << result;
    }
}
