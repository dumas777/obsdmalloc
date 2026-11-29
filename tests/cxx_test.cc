// C++ under obsdmalloc: operator new/delete (plain, array, sized, aligned),
// the standard containers, exceptions (which allocate) and threads.  Run
// with LD_PRELOAD=libobsdmalloc.so.  Exits 0 on success.
#include <sys/resource.h>
#include <sys/wait.h>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <memory>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>
#include <unistd.h>

#if defined(__linux__) || defined(__CYGWIN__)
#include <malloc.h>
#else
extern "C" size_t malloc_usable_size(void *);
#endif

struct alignas(256) Big {
	char c[300];
};

static int failures;

static void
check(bool ok, const char *what)
{
	std::printf("%-24s %s\n", what, ok ? "ok" : "FAIL");
	if (!ok)
		failures++;
}

int
main()
{
	void *z = std::malloc(0);

	if (z == nullptr || malloc_usable_size(z) != 0) {
		std::printf("malloc is not obsdmalloc's\n");
		return 2;
	}
	std::free(z);

	{
		std::vector<std::string> v;
		for (int i = 0; i < 100000; i++)
			v.push_back(std::string(i % 100, 'x') + std::to_string(i));
		std::map<int, std::string> m;
		for (int i = 0; i < 20000; i++)
			m[i] = v[i];
		check(m[19999] == v[19999] && v.size() == 100000, "cxx_containers");
	}
	{
		Big *b = new Big;
		Big *a = new Big[7];
		bool ok = (reinterpret_cast<uintptr_t>(b) & 255) == 0 &&
		    (reinterpret_cast<uintptr_t>(a) & 255) == 0;
		delete b;
		delete[] a;
		check(ok, "cxx_aligned_new");
	}
	{
		bool caught = false;
		try {
			throw std::runtime_error(std::string(1000, 'e'));
		} catch (const std::exception &e) {
			caught = std::strlen(e.what()) == 1000;
		}
		check(caught, "cxx_exceptions");
	}
	{
		std::vector<std::thread> t;
		for (int i = 0; i < 16; i++)
			t.emplace_back([i] {
				std::vector<std::unique_ptr<int[]>> v;
				for (int j = 0; j < 20000; j++) {
					v.emplace_back(new int[1 + (i + j) % 500]);
					if (v.size() > 100)
						v.erase(v.begin());
				}
			});
		for (auto &x : t)
			x.join();
		check(true, "cxx_threads");
	}
	{
		// a double delete must abort
		struct rlimit rl = { 0, 0 };
		setrlimit(RLIMIT_CORE, &rl);
		pid_t pid = fork();
		if (pid == 0) {
			// volatile: new/delete pairs may otherwise be elided
			int *volatile p = new int[4];
			delete[] p;
			delete[] p;
			_exit(0);
		}
		int status;
		waitpid(pid, &status, 0);
		check(WIFSIGNALED(status) && WTERMSIG(status) == SIGABRT,
		    "cxx_double_delete");
	}
	return failures != 0;
}
