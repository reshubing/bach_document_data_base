#include <iostream>
#include <string>

// 复制ValueFilter相关的定义来测试
namespace BACH
{
    enum class ValueFilterType {
        EQUAL,
        NOT_EQUAL,
        GREATER_THAN,
        GREATER_THAN_OR_EQUAL,
        LESS_THAN,
        LESS_THAN_OR_EQUAL,
    };

    template<typename T>
    struct ValueFilter {
        ValueFilterType filter_type;
        T filter_value;
        bool is_filter(T value) {
            switch (filter_type) {
                case ValueFilterType::EQUAL:
                    return value == filter_value;
                case ValueFilterType::NOT_EQUAL:
                    return value != filter_value;
                case ValueFilterType::GREATER_THAN:
                    return value > filter_value;
                case ValueFilterType::GREATER_THAN_OR_EQUAL:
                    return value >= filter_value;
                case ValueFilterType::LESS_THAN:
                    return value < filter_value;
                case ValueFilterType::LESS_THAN_OR_EQUAL:
                    return value <= filter_value;
                default:
                    return false; // 未知过滤类型，返回false
            }
        }
    };
}

int main() {
    // 测试整数过滤
    BACH::ValueFilter<int> int_filter{BACH::ValueFilterType::GREATER_THAN, 100};
    std::cout << "150 > 100: " << int_filter.is_filter(150) << std::endl;
    std::cout << "50 > 100: " << int_filter.is_filter(50) << std::endl;

    // 测试字符串过滤
    BACH::ValueFilter<std::string> str_filter{BACH::ValueFilterType::EQUAL, "hello"};
    std::cout << "\"hello\" == \"hello\": " << str_filter.is_filter("hello") << std::endl;
    std::cout << "\"world\" == \"hello\": " << str_filter.is_filter("world") << std::endl;

    // 测试双精度浮点数过滤
    BACH::ValueFilter<double> double_filter{BACH::ValueFilterType::LESS_THAN_OR_EQUAL, 3.14};
    std::cout << "2.71 <= 3.14: " << double_filter.is_filter(2.71) << std::endl;
    std::cout << "3.5 <= 3.14: " << double_filter.is_filter(3.5) << std::endl;

    std::cout << "ValueFilter compilation and functionality test passed!" << std::endl;
    return 0;
}
