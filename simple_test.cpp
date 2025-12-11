#include <iostream>
#include <vector>
#include <string>
#include <unordered_map>

// 简化的测试来验证嵌套主键逻辑
int main() {
    // 模拟schema设置
    std::vector<bool> is_nested_primary(14, false);
    is_nested_primary[10] = true; // departments.name

    std::cout << "Testing nested primary key setup:" << std::endl;
    std::cout << "is_nested_primary.size(): " << is_nested_primary.size() << std::endl;
    for (size_t i = 0; i < is_nested_primary.size(); ++i) {
        if (is_nested_primary[i]) {
            std::cout << "Field index " << i << " is marked as nested primary" << std::endl;
        }
    }

    // 模拟字段索引
    std::unordered_map<std::string, size_t> field_index = {
        {"company", 0},
        {"founded", 1},
        {"isPublic", 2},
        {"employees", 3},
        {"ceo", 4},
        {"headquarters", 5},
        {"headquarters.country", 6},
        {"headquarters.city", 7},
        {"headquarters.address", 8},
        {"departments", 9},
        {"departments.name", 10},
        {"departments.manager", 11},
        {"departments.memberCount", 12},
        {"tags", 13}
    };

    // 测试查找
    auto it = field_index.find("departments.name");
    if (it != field_index.end()) {
        size_t idx = it->second;
        std::cout << "departments.name field index: " << idx << std::endl;
        std::cout << "is_nested_primary[" << idx << "]: " << (is_nested_primary[idx] ? "true" : "false") << std::endl;
    }

    std::cout << "Simple test completed successfully!" << std::endl;
    return 0;
}
