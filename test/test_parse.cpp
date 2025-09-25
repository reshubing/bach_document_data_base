#include "BACH/memory/DocumentCollectionManager.h"
#include <cassert>
#include <iostream>

int main() {
    // 创建测试schema
    BACH::CollectionSchema schema;
    schema.fields = {
        {"name", BACH::FieldType::STRING, true},
        {"age", BACH::FieldType::INT64, false}
    };
    schema.primary_key_fields = {"name"};
    schema.field_index = {{"name", 0}, {"age", 1}};

    // 创建collection
    BACH::DocumentCollection collection(1, "test");
    collection.set_schema(schema);

    // 测试JSON
    std::string json = R"({"name":"Alice","age":"30"})";

    auto [pk, doc_val] = collection.parse_doc_value(json);

    // 检查pk
    assert(pk == "Alice");

    // 检查doc_val: age是索引1, 值"30"
    assert(doc_val == "1:30");

    std::cout << "test_parse_doc_value passed!" << std::endl;
    return 0;
}
