#pragma once
#include <alpm.h>
#include <algorithm>
#include <cctype>
#include <memory>
#include <string>

namespace pacmkr::dependency {
using Expression = std::unique_ptr<alpm_depend_t, decltype(&alpm_dep_free)>;

inline Expression parse(const std::string& text) {
    Expression value{alpm_dep_from_string(text.c_str()), &alpm_dep_free};
    if (!value || !value->name || !*value->name || *value->name == '-' || *value->name == '.' || value->desc ||
        text.find('\0') != std::string::npos ||
        !std::all_of(value->name, value->name + std::char_traits<char>::length(value->name), [](unsigned char c) {
            return std::isalnum(c) || c == '@' || c == '.' || c == '_' || c == '+' || c == '-';
        }) || (value->mod != ALPM_DEP_MOD_ANY &&
            (!value->version || !*value->version || std::string(value->version).find_first_of("<>= \t\r\n") != std::string::npos)))
        value.reset();
    return value;
}
}
