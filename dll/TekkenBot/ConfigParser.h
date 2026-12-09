#pragma once
#include <charconv>
#include <cstdint>
#include <fstream>
#include <map>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

// Reads memory_address.ini: sections of "key = value value ...", where every
// value is a hexadecimal number, with or without the 0x prefix.
class ConfigParser {
private:
    std::map<std::string, std::map<std::string, std::vector<uintptr_t>>> config_data;

    static std::string trim(const std::string& text) {
        const size_t first = text.find_first_not_of(" \t\r");
        if (first == std::string::npos) return {};
        return text.substr(first, text.find_last_not_of(" \t\r") - first + 1);
    }

    // Empty when one of the values is not a hexadecimal number. The entry
    // then counts as missing, which the reader reports: taking "0x1G40" for
    // 1, as a lenient parser does, sends it to the wrong address instead.
    static std::vector<uintptr_t> parse_hex_values(const std::string& value) {
        static constexpr char separators[] = " \t,";
        std::vector<uintptr_t> result;
        for (size_t start = value.find_first_not_of(separators); start != std::string::npos;) {
            size_t end = value.find_first_of(separators, start);
            if (end == std::string::npos) end = value.size();
            std::string_view token(value.data() + start, end - start);
            if (token.size() > 2 && token[0] == '0' && (token[1] == 'x' || token[1] == 'X')) token.remove_prefix(2);
            uintptr_t number = 0;
            const auto parsed = std::from_chars(token.data(), token.data() + token.size(), number, 16);
            if (parsed.ec != std::errc{} || parsed.ptr != token.data() + token.size()) return {};
            result.push_back(number);
            start = value.find_first_not_of(separators, end);
        }
        return result;
    }

public:
    bool load(const std::string& filename) {
        std::ifstream file(filename);
        if (!file.is_open()) {
            return false;
        }

        std::string current_section;
        std::string line;
        bool first_line = true;

        while (std::getline(file, line)) {
            // An editor may have saved the file with a UTF-8 byte order mark.
            if (first_line && line.rfind("\xEF\xBB\xBF", 0) == 0) line.erase(0, 3);
            first_line = false;

            // Drop the comment and the surrounding whitespace
            line = trim(line.substr(0, line.find_first_of("#;")));
            if (line.empty()) continue;

            // Section header: [section]
            if (line.front() == '[' && line.back() == ']') {
                current_section = trim(line.substr(1, line.size() - 2));
                continue;
            }

            // key = value
            const size_t delimiter_pos = line.find('=');
            if (delimiter_pos != std::string::npos) {
                const std::string key = trim(line.substr(0, delimiter_pos));
                const std::string value = trim(line.substr(delimiter_pos + 1));

                if (!current_section.empty() && !key.empty()) {
                    config_data[current_section][key] = parse_hex_values(value);
                }
            }
        }

        return true;
    }

    const std::map<std::string, std::map<std::string, std::vector<uintptr_t>>>& data() const {
        return config_data;
    }
};
