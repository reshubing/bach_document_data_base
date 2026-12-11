#pragma once

#include <atomic>
#include <cassert>
#include <fcntl.h>
#include <iomanip>
#include <iostream>
#include <string>
#include <sys/types.h>
#include <sys/stat.h>
#include <unistd.h>
#include "BLEND/utils/utils.h"

namespace BLEND {
	struct LogicalReadStats {
		uint64_t calls = 0;
		uint64_t bytes = 0;
	};
	void ResetLogicalReadStats();
	LogicalReadStats GetLogicalReadStats();

	class FileReader final {
	public:
		FileReader(const std::string& file_path, size_t id = 0);
		FileReader(const FileReader& x) = delete;
		FileReader(FileReader&& x) = delete;
		~FileReader();

		bool AddRef();
		void DecRef();
		size_t get_id() const { return id; }

		bool fread(void* buf, size_t count, size_t offset = 0) const;
		bool rread(void* buf, size_t count, size_t offset = 0) const;
		off_t file_size() const { return sb.st_size; }
	private:
		int32_t fd = 0;
		size_t id = 0;
		std::atomic<idx_t> ref = 1;
		struct stat sb {};
	};

	// FileReaderRef：FileReader 引用的 RAII 句柄（move-only）。
	// 语义：接管一个「已被 AddRef 的借用引用」（如 FileReaderCache::find 的返回值），
	// 析构/被覆盖时自动 DecRef，从而杜绝 find() 的 AddRef 无人配对导致的引用泄漏，
	// 以及归并/查询路径上「借用中的 FileReader 被并发裸 delete」引发的悬垂读崩溃。
	// 通过 operator-> 透明转发，持有者无需修改既有的 reader->xxx() 调用。
	class FileReaderRef final {
	public:
		FileReaderRef() = default;
		// 接管一个已 AddRef 的引用（不再额外 AddRef）。
		explicit FileReaderRef(FileReader* r) noexcept : p(r) {}
		FileReaderRef(const FileReaderRef&) = delete;
		FileReaderRef& operator=(const FileReaderRef&) = delete;
		FileReaderRef(FileReaderRef&& o) noexcept : p(o.p) { o.p = nullptr; }
		FileReaderRef& operator=(FileReaderRef&& o) noexcept
		{
			if (this != &o)
			{
				if (p) p->DecRef();
				p = o.p;
				o.p = nullptr;
			}
			return *this;
		}
		~FileReaderRef() { if (p) p->DecRef(); }

		FileReader* operator->() const noexcept { return p; }
		FileReader& operator*() const noexcept { return *p; }
		FileReader* get() const noexcept { return p; }
		explicit operator bool() const noexcept { return p != nullptr; }

	private:
		FileReader* p = nullptr;
	};
}
