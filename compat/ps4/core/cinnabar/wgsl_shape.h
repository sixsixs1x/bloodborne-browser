#pragma once
#include <string>
#include <string_view>
#include <vector>

namespace Shader::Backend::WGSL {
std::string Shape(std::string_view body, std::vector<bool>& declared);
}
