#pragma once

#include <mutex>
#include <condition_variable>

namespace BLEND
{
	// 写者优先的共享互斥锁
	//
	// 背景：std::shared_mutex 在 glibc 上经 pthread_rwlock 实现，默认为
	// PTHREAD_RWLOCK_PREFER_READER（读者优先）。当查询线程长时间持读锁（例如在
	// get_memory_xy_node_info_from_memory_lca_node_info 中整批拷贝 DocumentEntry，
	// 含大块 content 字符串）且 6 个 querier 反复重取时，写线程（add_document /
	// switch_active_shard 的 unique_lock）会被读者无限饿死：读者优先语义下新读者
	// 不为等待中的写者让路，写者永远等不到 readers==0 的窗口。表现为 Phase 2 中
	// writes/loads 完全冻结而 queries 持续推进（已由 gdb 全线程栈确认）。
	//
	// 本锁采用写者优先策略：一旦有写者在等待，新读者阻塞，直到写者获取并释放锁，
	// 从而保证写者不会被读者饿死；无写者时读者之间仍可并发。接口与 std::shared_mutex
	// 兼容（lock/unlock/lock_shared/unlock_shared），可直接用于 std::unique_lock /
	// std::shared_lock。
	class wp_shared_mutex
	{
	public:
		wp_shared_mutex() = default;
		~wp_shared_mutex() = default;
		wp_shared_mutex(const wp_shared_mutex&) = delete;
		wp_shared_mutex& operator=(const wp_shared_mutex&) = delete;

		// 排他锁（写者）
		void lock()
		{
			std::unique_lock<std::mutex> lk(mtx_);
			++waiting_writers_;
			cv_write_.wait(lk, [&] {
				return active_readers_ == 0 && !writer_active_;
			});
			--waiting_writers_;
			writer_active_ = true;
		}

		void unlock()
		{
			std::unique_lock<std::mutex> lk(mtx_);
			writer_active_ = false;
			// 优先唤醒一个等待的写者；无写者时唤醒所有读者
			if (waiting_writers_ > 0)
				cv_write_.notify_one();
			else
				cv_read_.notify_all();
		}

		// 共享锁（读者）
		void lock_shared()
		{
			std::unique_lock<std::mutex> lk(mtx_);
			// 写者优先：写者活跃或有写者在等待时，新读者阻塞
			cv_read_.wait(lk, [&] {
				return !writer_active_ && waiting_writers_ == 0;
			});
			++active_readers_;
		}

		void unlock_shared()
		{
			std::unique_lock<std::mutex> lk(mtx_);
			--active_readers_;
			if (active_readers_ == 0)
				cv_write_.notify_one(); // 唤醒一个等待的写者
		}

	private:
		std::mutex mtx_;
		std::condition_variable cv_read_;
		std::condition_variable cv_write_;
		int active_readers_ = 0;
		int waiting_writers_ = 0;
		bool writer_active_ = false;
	};
}
