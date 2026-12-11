# Blend 文档数据库内核

Blend 是一个 C++20 嵌入式文档数据库内核。它支持按 Schema 写入 JSON 文档，通过位图过滤和投影查询嵌套数组元素，并通过 Memtable、SSTable 和 compaction 管理数据。

## 安装与构建

在 Linux x86-64 上构建。CPU 需要支持 `POPCNT` 和 `BMI2`。需要 CMake 3.16 或更新版本、支持 C++20 的编译器（例如 GCC 12），以及已经构建并安装的 [Folly](https://github.com/facebook/folly#build-notes) 和其依赖。Folly 的安装需要提供 CMake 包和 `Folly::folly` 目标。若 Folly 安装到了自定义目录，在配置时追加 `-DCMAKE_PREFIX_PATH=/path/to/prefix`。`dynamic_bitset` 头文件及其许可随源码提供。

在仓库根目录执行以下命令：

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build --parallel 2
ctest --test-dir build --output-on-failure
```

构建生成 `build/libblend.a`、`build/blend_generate` 和 `build/blend_synth_check`。如果在自己的 CMake 工程里嵌入 Blend，可用 `add_subdirectory` 引入源码目录，然后把应用链接到 `Blend::blend`。

## 导入示例数据并查询

```sh
work_dir=$(mktemp -d)
./build/blend_generate --out "$work_dir/data" --docs 100 --files 2 --a 2 --b 3 --threads 1
./build/blend_synth_check --data "$work_dir/data" --storage "$work_dir/db"
```

生成器将文档写入 `part_*.jsonl`，每行一个 JSON 对象，并生成 `manifest.json` 作为校验基准。`blend_synth_check` 读取目录下的 `.jsonl` 分片，逐行写入与示例 Schema 匹配的文档，并运行固定查询。它按同一个 `a.b` 元素筛选 `c3` 为偶数的项，再统计这些元素的数量以及 `c7` 的合计。校验覆盖内存和落盘路径，也会修改示例库中的第一条文档来验证更新。程序返回 `0` 表示校验通过。每次运行都应使用新的 `--storage` 路径。

`blend_synth_check` 是使用固定 Schema 和预期结果的验证工具。导入自己的 JSONL 数据时，通过 C++ API 定义 Schema 并写入。

## 通过 C++ API 导入和查询自己的数据

1. 引入 `BLEND/db/DB.h` 和 `BLEND/db/Transaction.h`，通过 `BLEND::Options::STORAGE_DIR` 配置存储目录，再构造 `BLEND::DB`。
2. 按文档字段定义 `BLEND::CollectionSchema`，用 `DB::AddCollection` 注册集合并取得集合 ID。嵌套 Schema 示例见 [`tools/synth/synth_schema.h`](tools/synth/synth_schema.h)。
3. 逐行读取 JSONL，在 `DB::BeginTransaction()` 返回的事务上调用 `Transaction::AddDocument(collection_id, line)`。返回 `0` 或 `BLEND::MAXDOCID` 时应检查写入失败。按批结束写事务的作用域，再开启读事务。
4. 用 `Transaction::QueryElements` 按字段 ID 和 `ValueFilter` 筛选嵌套元素，再调用 `Transaction::ProjectedElements` 取出投影字段。只需统计数量和求和时，可使用 `Transaction::StartBitmapFilter` 和 `Transaction::AggregateBitmapField`。

可运行的完整实现见 [`tools/synth/synth_check.cpp`](tools/synth/synth_check.cpp) 中的导入循环、`run_query` 和 `run_aggregate`。
