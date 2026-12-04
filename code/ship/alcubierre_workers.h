#pragma once

// A small pool of worker threads for the Alcubierre transit solves (lattice and interior lighting). The workers run
// only the plain-data jobs handed to them (pure alcubierre:: math on a snapshot taken by the main thread); they
// touch no engine state.

#include <atomic>
#include <condition_variable>
#include <mutex>
#include <new>
#include <system_error>
#include <thread>
#include <vector>

namespace alcubierre_workers {

// `count` items run `run(context, item)` once each, on any thread. A batch must outlive its run: the submitter
// waits for it to be done before the memory behind `context` goes away.
struct Batch {
	void (*run)(void* context, int item) = nullptr;
	void* context = nullptr;
	int count = 0;
	int next = 0;                      // next unclaimed item, guarded by the pool mutex
	std::atomic<int> finished{0};
	bool queued = false;               // guarded by the pool mutex

	bool done() const { return finished.load(std::memory_order_acquire) >= count; }
};

class Pool {
  public:
	// `thread_init`, when set, runs once on each worker thread before it takes work.
	explicit Pool(int worker_count, void (*thread_init)() = nullptr) : m_thread_init(thread_init)
	{
		for (int i = 0; i < worker_count; ++i) {
			try {
				m_threads.emplace_back(&Pool::thread_main, this);
			} catch (const std::system_error&) {
				// Thread creation can fail on a resource-constrained host. Keep any workers that
				// started; submit() runs inline if none did. Unwinding here would terminate.
				break;
			} catch (const std::bad_alloc&) {
				break;
			}
		}
	}

	~Pool()
	{
		{
			std::lock_guard<std::mutex> lock(m_mutex);
			m_stop = true;
		}
		m_work.notify_all();
		for (auto& thread : m_threads) {
			thread.join();
		}
	}

	Pool(const Pool&) = delete;
	Pool& operator=(const Pool&) = delete;

	int worker_count() const { return static_cast<int>(m_threads.size()); }

	void submit(Batch& batch)
	{
		batch.finished.store(0, std::memory_order_relaxed);
		if (batch.count <= 0) {
			return;
		}
		if (m_threads.empty()) {
			const int count = batch.count;
			for (int item = 0; item < count; ++item) {
				execute(batch, item);
			}
			return;
		}
		{
			std::lock_guard<std::mutex> lock(m_mutex);
			batch.next = 0;
			batch.queued = true;
			m_queue.push_back(&batch);
		}
		m_work.notify_all();
	}

	// Runs queued items on the calling thread until `batch` is done.
	void wait(Batch& batch)
	{
		while (!batch.done()) {
			Batch* claimed = nullptr;
			int item = 0;
			{
				std::unique_lock<std::mutex> lock(m_mutex);
				if (!claim(claimed, item)) {
					m_idle.wait(lock, [&batch] { return batch.done(); });
					continue;
				}
			}
			execute(*claimed, item);
		}
	}

  private:
	// Takes the next item of the oldest batch that has one left. The mutex must be held.
	bool claim(Batch*& batch, int& item)
	{
		while (!m_queue.empty()) {
			Batch* front = m_queue.front();
			if (front->next < front->count) {
				batch = front;
				item = front->next++;
				if (front->next >= front->count) {
					front->queued = false;
					m_queue.erase(m_queue.begin());
				}
				return true;
			}
			front->queued = false;
			m_queue.erase(m_queue.begin());
		}
		return false;
	}

	void execute(Batch& batch, int item)
	{
		const int count = batch.count;
		batch.run(batch.context, item);
		// Publishing the last completion permits immediate reuse or destruction by the caller.
		if (batch.finished.fetch_add(1, std::memory_order_acq_rel) + 1 == count) {
			std::lock_guard<std::mutex> lock(m_mutex);
			m_idle.notify_all();
		}
	}

	void thread_main()
	{
		if (m_thread_init) {
			m_thread_init();
		}
		for (;;) {
			Batch* claimed = nullptr;
			int item = 0;
			{
				std::unique_lock<std::mutex> lock(m_mutex);
				m_work.wait(lock, [this, &claimed, &item] { return m_stop || claim(claimed, item); });
				if (m_stop) {
					return;
				}
			}
			execute(*claimed, item);
		}
	}

	std::mutex m_mutex;
	std::condition_variable m_work;
	std::condition_variable m_idle;
	std::vector<Batch*> m_queue;
	std::vector<std::thread> m_threads;
	void (*m_thread_init)() = nullptr;
	bool m_stop = false;
};

} // namespace alcubierre_workers
