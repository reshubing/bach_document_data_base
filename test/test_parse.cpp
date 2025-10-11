#include "BACH/memory/DocumentEntry.h"
#include "BACH/memory/DocumentCollectionManager.h"  // 为了CollectionSchema定义
#include <cassert>
#include <iostream>
#include <limits>

// 简化的CollectionSchema用于测试
struct SimpleCollectionSchema {
    std::vector<BACH::FieldDefinition> fields;
    std::vector<std::string> primary_key_fields;
    std::unordered_map<std::string, size_t> field_index;
    std::vector<size_t> pre;
    std::vector<bool> is_nested_primary;
};

void test_document_entry_parse() {
    // 创建测试schema - 基于用户提供的复杂JSON示例
    SimpleCollectionSchema schema;
    schema.fields = {
        // 根级字段
        {"company", BACH::FieldType::STRING, true},      // 主键
        {"founded", BACH::FieldType::INT64, false},
        {"isPublic", BACH::FieldType::BOOL, false},
        {"employees", BACH::FieldType::INT64, false},
        {"ceo", BACH::FieldType::NIL, false},
        {"headquarters", BACH::FieldType::GROUP, false},
        // headquarters对象字段
        {"headquarters.country", BACH::FieldType::STRING, false},
        {"headquarters.city", BACH::FieldType::STRING, false},
        {"headquarters.address", BACH::FieldType::STRING, false},
        // departments数组和其中的对象字段
        {"departments", BACH::FieldType::GROUPARRAY, false},
        {"departments.name", BACH::FieldType::STRING, false},
        {"departments.manager", BACH::FieldType::STRING, false},
        {"departments.memberCount", BACH::FieldType::INT64, false},
        // tags数组
        {"tags", BACH::FieldType::ARRAY, false}
    };
    schema.primary_key_fields = {"company"};
    schema.field_index = {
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
    // 暂时简化pre和is_nested_primary，设为空
    schema.pre = std::vector<size_t>(schema.fields.size(), std::numeric_limits<size_t>::max());
    schema.is_nested_primary = std::vector<bool>(schema.fields.size(), false);

    // 创建DocumentEntry
    BACH::DocumentEntry entry;

    // 测试JSON - 用户提供的复杂示例
    std::string json = R"(
    {
        "company": "科技有限公司",
        "founded": 2020,
        "isPublic": false,
        "headquarters": {
            "country": "中国",
            "city": "深圳",
            "address": "南山区科技园路1号"
        },
        "employees": 250,
        "departments": [
            {
                "name": "b",
                "manager": "赵六",
                "memberCount": 120
            },
            {
                "manager": "孙七",
                "name": "a",
                "memberCount": 30
            },
            {
                "name": "c",
                "manager": "孙七",
                "memberCount": 30
            }
        ],
        "tags": ["科技", "创新", "软件"],
        "ceo": null
    })";

    // 类型转换
    BACH::CollectionSchema bach_schema;
    bach_schema.fields = schema.fields;
    bach_schema.primary_key_fields = schema.primary_key_fields;
    bach_schema.field_index = schema.field_index;
    bach_schema.pre = schema.pre;
    bach_schema.is_nested_primary = schema.is_nested_primary;

    std::cout << "begin test !!!" << std::endl; 

    // 调用parse_doc_value
    BACH::PrimaryKeyValue pk = entry.parse_doc_value(json, &bach_schema);


    // 验证主键
    assert(pk == "科技有限公司");
    std::cout << "Primary key verification passed: " << pk << std::endl;

    // 验证content是否正确存储了整个JSON
    assert(entry.content == json);
    std::cout << "Content storage verification passed" << std::endl;

    // 验证树结构是否构建成功
    assert(!entry.json_tree.empty());
    assert(!entry.json_field_pool.empty());
    std::cout << "Tree structure verification passed" << std::endl;
    std::cout << "json_tree size: " << entry.json_tree.size() << std::endl;
    std::cout << "json_field_pool size: " << entry.json_field_pool.size() << std::endl;

    // 验证根对象有子节点
    assert(!entry.json_tree[0].empty());
    std::cout << "Root object has " << entry.json_tree[0].size() << " child fields" << std::endl;

    // 对json_tree进行排序
    entry.sort_json_tree();

    // 打印json_tree
    std::cout << "\n=== json_tree ===" << std::endl;
    for (size_t i = 0; i < entry.json_tree.size(); ++i) {
        std::cout << "json_tree[" << i << "]: ";
        for (size_t j = 0; j < entry.json_tree[i].size(); ++j) {
            std::cout << (int)entry.json_tree[i][j];
            if (j < entry.json_tree[i].size() - 1) {
                std::cout << ",";
            }
        }
        std::cout << std::endl;
    }

    // 打印json_field_pool
    std::cout << "\n=== json_field_pool ===" << std::endl;
    for (size_t i = 0; i < entry.json_field_pool.size(); ++i) {
        const auto& field = entry.json_field_pool[i];
        std::cout << "json_field_pool[" << i << "]: type=" << (int)field.field_type_index
                  << ", begin=" << field.begin << ", end=" << field.end;
        // 打印对应的JSON内容片段
        if (field.begin < entry.content.size() && field.end <= entry.content.size() && field.begin <= field.end) {
            std::string value = entry.content.substr(field.begin, field.end - field.begin);
            std::cout << ", value='" << value << "'";
        }
        std::cout << std::endl;
    }

    std::cout << "test_document_entry_parse passed!" << std::endl;
}

int main() {
    // 新的DocumentEntry测试
    test_document_entry_parse();

    return 0;
}
