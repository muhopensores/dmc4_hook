#pragma once

#include <charconv>
#include <map>
#include <optional>
#include <exception>
#include <string>
#include <type_traits>

namespace utility {
    class Config {
    public:
        Config(const std::string& file_path = "");

        bool load(const std::string& file_path);
        bool save(const std::string& file_path);

        // Helper for differentiating between boolean and arithmetic values.
        template <typename T>
        using is_arithmetic_not_bool = std::bool_constant<std::is_arithmetic_v<T> && !std::is_same_v<T, bool>>;

        template <typename T>
        static constexpr bool is_arithmetic_not_bool_v = is_arithmetic_not_bool<T>::value;

        // get method for arithmetic types.
        template <typename T>
        std::optional<typename std::enable_if_t<is_arithmetic_not_bool_v<T>, T>> get(const std::string& key) const {
            auto value = get(key);

            if (!value) {
                return {};
            }

            try {
                // Use the correct conversion function based on the type.
                if constexpr (std::is_integral_v<T>) {
                    if constexpr (std::is_unsigned_v<T>) {
                        return (T)std::stoul(*value);
                    }
                    else {
                        return (T)std::stol(*value);
                    }
                }
                else {
                    return (T)std::stod(*value);
                }
            }
            catch (const std::exception&) {
                return {};
            }
        }

        // get method for boolean types.
        template <typename T>
        std::optional<typename std::enable_if_t<std::is_same_v<T, bool>, T>> get(const std::string& key) const {
            auto value = get(key);

            if (!value) {
                return {};
            }

            if (*value == "true") {
                return true;
            }

            if (*value == "false") {
                return false;
            }

            return {};
        }

        // get method for strings.
        std::optional<std::string> get(const std::string& key) const;

        // set method for arithmetic types.
        template <typename T>
        void set(const std::string& key, typename std::enable_if_t<is_arithmetic_not_bool_v<T>, T> value) {
            if constexpr (std::is_floating_point_v<T>) {
                // the shortest text that reads back as the same value (to_string keeps 6 decimals): what is loaded again,
                // or loaded on another machine (an online session's host settings), is the value in memory
                char text[64];
                const auto res = std::to_chars(text, text + sizeof text, value);
                set(key, std::string(text, res.ptr));
            } else {
                set(key, std::to_string(value));
            }
        }

        // set method for boolean types.
        template <typename T>
        void set(const std::string& key, typename std::enable_if_t<std::is_same_v<T, bool>, T> value) {
            if (value) {
                set(key, "true");
            }
            else {
                set(key, "false");
            }
        }

        // set method for strings.
        void set(const std::string& key, const std::string& value);

        auto& get_key_values() {
            return m_key_values;
        }

        const auto& get_key_values() const {
            return m_key_values;
        }

    private:
        std::map<std::string, std::string> m_key_values;
    };
}
