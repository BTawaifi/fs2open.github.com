// Standalone regression: g++ -std=c++17 -O2 -pthread -Icode tools/alcubierre/tests/test_worker_pool.cpp -o /tmp/warp-worker-test
#include "ship/alcubierre_workers.h"

#include <array>
#include <atomic>
#include <cassert>
#include <memory>
#include <thread>

struct Job {
	std::array<int, 32> values{};
	alcubierre_workers::Batch batch;
};

static void solve(void* context, int index)
{
	auto& job = *static_cast<Job*>(context);
	++job.values[index];
}

int main()
{
	for (int threads : {0, 1, 4}) {
		alcubierre_workers::Pool pool(threads);
		for (int trial = 0; trial < 2000; ++trial) {
			auto job = std::make_unique<Job>();
			job->batch.context = job.get();
			job->batch.run = solve;
			for (int count : {1, 32, 3}) {
				job->values.fill(0);
				job->batch.count = count;
				pool.submit(job->batch);
				if (threads == 0) {
					assert(job->batch.done()); // No subsequent wait or render frame may be necessary.
				} else {
					while (!job->batch.done()) {
						std::this_thread::yield();
					}
				}
				for (int i = 0; i < 32; ++i) {
					assert(job->values[i] == (i < count ? 1 : 0));
				}
			} // After the last completion the owner immediately destroys the job.
		}
	}
}
