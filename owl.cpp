#include <iostream>
#include <algorithm>
#include <vector>
#include <memory>
#include <cmath>
#include <chrono>
#include <array>
#include <span>
#include <system_error>
#include <string>
#include <string_view>
#include <fcntl.h>
#include <unistd.h>
#include <poll.h>
#include <sys/wait.h>
#include <sys/types.h>
#include <sys/syscall.h>
#include <spawn.h>
#include <ncurses.h>
#include <cstdio>
#include <libowl.h>

// bitwise operators for enum class flags
template <typename Enumeration, typename = typename std::enable_if<std::is_enum<Enumeration>::value, Enumeration>::type>
Enumeration operator&(Enumeration a, Enumeration b)
{return static_cast<Enumeration>(static_cast<typename std::underlying_type<Enumeration>::type>(a) & static_cast<typename std::underlying_type<Enumeration>::type>(b));}
template <typename Enumeration, typename = typename std::enable_if<std::is_enum<Enumeration>::value, Enumeration>::type>
Enumeration operator|(Enumeration a, Enumeration b)
{return static_cast<Enumeration>(static_cast<typename std::underlying_type<Enumeration>::type>(a) | static_cast<typename std::underlying_type<Enumeration>::type>(b));}
template <typename Enumeration, typename = typename std::enable_if<std::is_enum<Enumeration>::value, Enumeration>::type>
Enumeration& operator&=(Enumeration& a, Enumeration b)
{return a = a & b;}
template <typename Enumeration, typename = typename std::enable_if<std::is_enum<Enumeration>::value, Enumeration>::type>
Enumeration& operator|=(Enumeration& a, Enumeration b)
{return a = a | b;}
template <typename Enumeration, typename = typename std::enable_if<std::is_enum<Enumeration>::value, Enumeration>::type>
Enumeration operator~(Enumeration a)
{return static_cast<Enumeration>(~static_cast<typename std::underlying_type<Enumeration>::type>(a));}
template <typename Enumeration, typename = typename std::enable_if<std::is_enum<Enumeration>::value, Enumeration>::type>
Enumeration operator>>(Enumeration a, Enumeration b)
{return static_cast<Enumeration>(static_cast<typename std::underlying_type<Enumeration>::type>(a) >> static_cast<typename std::underlying_type<Enumeration>::type>(b));}
template <typename Enumeration, typename = typename std::enable_if<std::is_enum<Enumeration>::value, Enumeration>::type>
Enumeration operator<<(Enumeration a, Enumeration b)
{return static_cast<Enumeration>(static_cast<typename std::underlying_type<Enumeration>::type>(a) << static_cast<typename std::underlying_type<Enumeration>::type>(b));}

namespace process {

class PipeBuffer {
public:
	/* Get span for used buffer area */
	std::span<const uint8_t> get() const
	{
		return {mbuf.begin(), mpos};
	}

	/* Get span for free buffer area.
	 * When buffer is full an additional buf_size will be allocated */
	std::span<uint8_t> get_free()
	{
		if ((mbuf.size() - mpos) < 1)
			mbuf.insert(mbuf.end(), buf_size, 0);
		return {&mbuf[mpos], mbuf.size() - mpos};
	}

	/* Commit bytes written to free buffer area as returned by get_free() */
	void commit(size_t bytes)
	{
		if (bytes > mbuf.size() - mpos) {
			throw std::invalid_argument("Pipebuffer::commit: Attempting commit of larger than buffer bytes");
		}
		mpos += bytes;
	}

	/* Clear content but keep allocated memory */
	void clear()
	{
		mpos = 0;
	}

	/* Buffer size will be incremented by buf_size when full */
	static constexpr inline std::size_t buf_size {4096};
private:
	std::size_t mpos {0};
	std::vector<uint8_t> mbuf;
};

struct FileDescriptor {
	FileDescriptor() = default;
	FileDescriptor(int fd)
		: mfd(fd)
	{}

	FileDescriptor(FileDescriptor&& other)
		: mfd(other.release())
	{}

	FileDescriptor& operator=(FileDescriptor&& other)
	{
		this->close();
		mfd = other.release();
		return *this;
	}

	/* Will close fd if not -1 */
	~FileDescriptor()
	{
		this->close();
	}

	FileDescriptor(const FileDescriptor&) = delete;
	FileDescriptor& operator=(const FileDescriptor&) = delete;

	bool valid() const
	{
		return mfd != -1;
	}

	void close()
	{
		if (mfd != -1) {
			::close(mfd);
			mfd = -1;
		}
	}

	int get() const
	{
		return mfd;
	}

	/* release and return fd -- dtor will not close fd*/
	int release()
	{
		const int fd = mfd;
		mfd = -1;
		return fd;
	}

private:
	int mfd {-1};
};

class ReadPipe {
public:
	ReadPipe() = default;
	ReadPipe(FileDescriptor fd)
		: mfd(std::move(fd))
	{}

	FileDescriptor& fd()
	{
		return mfd;
	}

	/* Read from pipe to buf. Bytes read returned */
	size_t read(std::span<uint8_t> buf)
	{
		std::size_t bytes = 0;
		if (!mfd.valid())
			return 0;

		while (bytes < buf.size()) {
			const ssize_t r = ::read(mfd.get(), buf.data() + bytes, buf.size() - bytes);
			if (r < 0) {
				const int e = errno;
				if (e == EAGAIN || EINTR)
					break;
				throw std::system_error(e, std::generic_category(), "pipe: failed read");
			}
			if (r == 0) { // EOF received
				mfd.close();
				break;
			}
			bytes += r;
		}
		return bytes;
	}

private:
	FileDescriptor mfd;
};

class WritePipe {
public:
	WritePipe() = default;
	WritePipe(FileDescriptor fd)
		: mfd(std::move(fd))
	{}

	FileDescriptor& fd()
	{
		return mfd;
	}

	/* Write from buf to pipe. Bytes written returned */
	size_t write(std::span<const uint8_t> buf)
	{
		if (!mfd.valid())
			return 0;

		const ssize_t r = ::write(mfd.get(), buf.data(), buf.size());
		if (r < 0) {
			const int e = errno;
			if (e == EAGAIN || EINTR)
				return 0;
			if (e == EPIPE) {
				mfd.close();
				return 0;
			}
			throw std::system_error(e, std::generic_category(), "pipe: failed write");
		}
		if (r == 0) { // EOF received
			mfd.close();
			return 0;
		}
		return r;
	}

private:
	FileDescriptor mfd;
};

/* Create new pipe and return read/write ends */
std::pair<ReadPipe, WritePipe> make_pipe()
{
	int pfd[2] = {-1,-1};
	if(pipe2(pfd, O_NONBLOCK | O_CLOEXEC) != 0)
		throw std::system_error(errno, std::generic_category(), "pipe: failed create");
	return std::make_pair<ReadPipe, WritePipe>(FileDescriptor(pfd[0]), FileDescriptor(pfd[1]));
}

class Args {
public:
	Args() = default;
	Args(std::string path, std::vector<std::string> args)
		: margs(std::move(args))
	{
		margs.insert(margs.begin(), std::move(path));
		mpargs.reserve(margs.size() + 2); // add path as first argument and nullptr as last
		std::for_each(margs.begin(), margs.end(), [&] (std::string& s) {mpargs.push_back(const_cast<char*>(s.c_str()));});
		mpargs.push_back(nullptr);
	}

	/* Vector of null terminated args.
	 * First char* points to path.
	 * Last char* equals nullptr.
	 * Valid during object lifetime. */
	const std::vector<char*>& args() const
	{
		return mpargs;
	}
private:
	std::vector<std::string> margs;
	std::vector<char*> mpargs;
};

struct Deleter {
	void operator()(posix_spawn_file_actions_t* action)
	{
		posix_spawn_file_actions_destroy(action);
	}
	void operator()(int* fd)
	{
		if (*fd > -1) {
			syscall(SYS_pidfd_send_signal, *fd, SIGILL, NULL, 0);
			siginfo_t info;
			waitid(P_PIDFD, *fd, &info, 0);
			close(*fd);
		}
	}
};

enum {
	POLL_PID,
	POLL_READ,
	POLL_WRITE,
	POLL_SIZE,
};

std::string run(const Args& args, const std::string& input)
{
	WritePipe parent_stdout;
	ReadPipe parent_stdin;
	int pidfd = -1;
	{
		WritePipe child_stdout;
		ReadPipe child_stdin;
		pid_t pid {-1};
		std::tie(parent_stdin, child_stdout) = make_pipe();
		std::tie(child_stdin, parent_stdout) = make_pipe();

		posix_spawn_file_actions_t action;
		if (posix_spawn_file_actions_init(&action) != 0)
			throw std::system_error(errno, std::generic_category(), "posix_spawn_file_actions_init: failed");
		auto at_exit = std::unique_ptr<posix_spawn_file_actions_t, Deleter>(&action);

		int r = 0;

		/* close parent end of pipes*/
		r = posix_spawn_file_actions_addclose(&action, parent_stdin.fd().get());
		if (r != 0)
			throw std::system_error(r, std::generic_category(), "posix_spawn_file_actions_addclose: failed");
		r = posix_spawn_file_actions_addclose(&action, parent_stdout.fd().get());
		if (r != 0)
			throw std::system_error(r, std::generic_category(), "posix_spawn_file_actions_addclose: failed");

		/* stdin from our pipe */
		r = posix_spawn_file_actions_adddup2(&action, child_stdin.fd().get(), STDIN_FILENO);
		if (r != 0)
			throw std::system_error(r, std::generic_category(), "posix_spawn_file_actions_adddup2: failed");

		/* stdout and stderr to our pipe */
		r = posix_spawn_file_actions_adddup2(&action, child_stdout.fd().get(), STDOUT_FILENO);
		if (r != 0)
			throw std::system_error(r, std::generic_category(), "posix_spawn_file_actions_adddup2: failed");
		r = posix_spawn_file_actions_adddup2(&action, child_stdout.fd().get(), STDERR_FILENO);
		if (r != 0)
			throw std::system_error(r, std::generic_category(), "posix_spawn_file_actions_adddup2: failed");

		/* spawn process*/
		if (posix_spawn(&pid, args.args()[0], &action, nullptr, args.args().data(), nullptr) != 0)
			throw std::system_error(errno, std::generic_category(), "posix_spawn: failed");

		/* open fd to process for polling */
		pidfd = (int) syscall(SYS_pidfd_open, pid, 0);
		if (pidfd < 0) {
			kill(pid, SIGKILL);
			int status = 0;
			waitpid(pid, &status, 0);
			throw std::system_error(errno, std::generic_category(), "pidfd_open: failed");
		}
	}
	auto at_exit = std::unique_ptr<int, Deleter>(&pidfd);

	struct pollfd pfd[POLL_SIZE];
	pfd[POLL_PID].fd = pidfd;
	pfd[POLL_PID].events = POLLIN | POLLHUP;
	pfd[POLL_PID].revents = 0;
	pfd[POLL_READ].fd = parent_stdin.fd().get();
	pfd[POLL_READ].events = POLLIN | POLLHUP;
	pfd[POLL_READ].revents = 0;
	pfd[POLL_WRITE].fd = parent_stdout.fd().get();
	pfd[POLL_WRITE].events = POLLOUT | POLLHUP;
	pfd[POLL_WRITE].revents = 0;

	auto data_to_child = std::span<const uint8_t>(reinterpret_cast<const uint8_t*>(input.data()), input.size());
	PipeBuffer buffer;
	const auto start_time = std::chrono::steady_clock::now();
	const std::chrono::milliseconds ptimeout(5000);

	while (true) {
		/* avoid busy waiting and poll for ready child
		 * with 10ms timeout */
		int r = poll(pfd, POLL_SIZE, 10);
		if (r < 0)
			throw std::system_error(errno, std::generic_category(), "poll: failed");
		if (pfd[POLL_PID].revents != 0) {
			/* finished */
			siginfo_t info {};
			r = waitid(P_PIDFD, pidfd, &info, WEXITED | WSTOPPED);
			if (r != 0)
				throw std::system_error(errno, std::generic_category(), "waitid: failed");
			switch(info.si_code) {
			case CLD_EXITED: /* verify returncode */
				if (info.si_status != 0)
					throw std::runtime_error("process returned non-zero: " + std::to_string(info.si_status));
				break; /* success !*/
			case CLD_KILLED: /* signal */
			case CLD_STOPPED:
			case CLD_DUMPED:
				throw std::runtime_error("process killed by signal: " + std::to_string(info.si_status));
			default:
				throw std::runtime_error("process exit unknown: " + std::to_string(info.si_code));
			}
			if (close(pidfd) != 0)
				throw std::system_error(errno, std::generic_category(), "process close: failed");
			pidfd = -1;
			/* set read flag to ensure read of any remaining data in pipe,
			 * unless already closed. */
			if ((pfd[POLL_READ].events & POLLIN) == POLLIN)
				pfd[POLL_READ].revents |= POLLIN;
		}

		/* read from child stdout */
		if (pfd[POLL_READ].revents != 0) {
			pfd[POLL_READ].revents = 0;
			/* read as long as whole buffer is consumed */
			while (true) {
				auto buf = buffer.get_free();
				const size_t bytes = parent_stdin.read(buf);
				if (bytes == 0) /* pipe closed if 0, stop polling */
					pfd[POLL_READ].events = 0;
				else
					buffer.commit(bytes);
				/* no more to read if whole buffer not consumed */
				if (bytes < buf.size())
					break;
			}
		}

		/* write to child stdin */
		if ((pfd[POLL_WRITE].revents & POLLOUT) == POLLOUT) {
			pfd[POLL_WRITE].revents = 0;
			const size_t bytes = parent_stdout.write(data_to_child);
			if (bytes > 0)
				data_to_child = data_to_child.subspan(bytes);
			/* close if no more to send */
			if (data_to_child.empty())
				parent_stdout.fd().close();
			/* Disable polling if pipe was closed */
			if (!parent_stdout.fd().valid())
				pfd[POLL_WRITE].events = 0;
		}

		if (pidfd < 0) /* done */
			break;

		if (std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start_time) > ptimeout)
			throw std::runtime_error("process timeout");
	}

	auto all_data = buffer.get();
	return std::string(reinterpret_cast<const char*>(all_data.data()), all_data.size());
}

} // namespace process

struct Size {
	int y {0};
	int x {0};
};

namespace ncurses::window {

static Size size(WINDOW* win)
{
	Size sz;
	getmaxyx(win, sz.y, sz.x);
	return sz;
}

} // ncurses::window

class Stdscr {
public:
	Stdscr()
		: pwin(::initscr())
	{}
	Stdscr(const Stdscr&) = delete;
	Stdscr& operator=(const Stdscr&) = delete;
	Stdscr(Stdscr&&) = delete;
	Stdscr& operator=(Stdscr&&) = delete;
	~Stdscr()
	{
		::endwin();
	}
	Size size() const
	{
		return ncurses::window::size(pwin);
	}
private:
	WINDOW *pwin;
};

static void print_usage()
{
	std::cout
		<< "owl, sensor log viewer\n"
		<< "Usage:   owl [OPTIONS]\n"
		<< "Example: owl -d /var/log/owld.db\n"
		<< "\n"
		<< "View sensor logs from database.\n"
		<< "\n"
		<< "Options:\n"
		<< "  -d/--database:        Path to database\n"
		<< "  -h/--help:            This message\n"
		<< "  --dump                Dump content of database to stdout\n"
		<< "\n"
		<< "Return values:\n"
		<< "  0 if OK\n";
}

struct Config {
	std::string database;
	bool dump {false};
};

enum class WindowType {
	graph1,
	graph1_info,
	graph2,
	graph2_info,
	footer,
	size, /* number of elements when used for array indexing */
};
static inline constexpr size_t Index(WindowType type)
{
	return static_cast<size_t>(type);
}

class Windows {
public:
	Windows() = delete;
	Windows(const Windows&) = delete;
	Windows& operator=(const Windows&) = delete;
	Windows(Windows&& other) = delete;
	Windows& operator=(Windows&& other) = delete;

	Windows(const Size& max)
	{
		resize(max);
	}

	struct WindowDescription {
		int lines {0};
		int cols {0};
		int y_begin {0};
		int x_begin {0};
	};

	void resize(const Size& max)
	{
		/* delete if already exists */
		std::for_each(mwindows.begin(), mwindows.end(),
			[](WINDOW* win) {
				if (win != nullptr) {
					::delwin(win);
					win = nullptr;
				}
			});

		/* Split windows into sections, top to bottom:
		 * - graph1
		 * - graph1 info
		 * - graph2
		 * - graph2 info
		 * - footer
		 */

		if (max.y < 10 || max.x < 10)
			return;

		std::array<WindowDescription, Index(WindowType::size)> winc;

		/* footer has a fixed size and calculations are based on that */
		constexpr int footer_lines {3};
		const int yavailable = max.y - footer_lines - 1;
		const int graph_size = yavailable / 2;
		const int graph1_ybegin = 0;
		const int graph1_yend = graph1_ybegin + graph_size;
		const int graph2_ybegin = graph1_yend + 1;
		const int graph2_yend = graph2_ybegin + graph_size;

		/* remaining area is split into graph1 and graph2 sections which
		 * each has their own info section  */
		winc[Index(WindowType::graph1)] = WindowDescription { .lines = graph_size, .cols = max.x, .y_begin = graph1_ybegin, .x_begin = 0};
		winc[Index(WindowType::graph1_info)] = WindowDescription { .lines = 1, .cols = max.x, .y_begin = graph1_yend - 1, .x_begin = 0};
		winc[Index(WindowType::graph2)] = WindowDescription { .lines = graph_size, .cols = max.x, .y_begin = graph2_ybegin, .x_begin = 0};
		winc[Index(WindowType::graph2_info)] = WindowDescription { .lines = 1, .cols = max.x, .y_begin = graph2_yend - 1, .x_begin = 0};
		winc[Index(WindowType::footer)] = WindowDescription {.lines = footer_lines, .cols = max.x, .y_begin = max.y - footer_lines, .x_begin = 0};

		for (size_t i = 0; i < Index(WindowType::size); ++i) {
			/* Skip if 0 lines in window */
			if (winc[i].lines == 0)
				continue;
			mwindows[i] = ::newwin(winc[i].lines, winc[i].cols, winc[i].y_begin, winc[i].x_begin);
			if (mwindows[i] == nullptr)
				goto error_exit;
		}

		/* support function keys */
		::keypad((*this)[WindowType::footer], 1);
		/* non-blocking input */
		::nodelay((*this)[WindowType::footer], 1);
		/* clear and refresh screen with new windows */
		::clear();
		::refresh();
		return;
error_exit:
		for (WINDOW* pwin : mwindows) {
			if (pwin != nullptr)
				::delwin(pwin);
		}
		throw std::runtime_error("Failed creating window");
	}

	WINDOW* operator[](WindowType type)
	{
		if (type >= WindowType::size || static_cast<int>(type) < 0)
			throw std::runtime_error("Window out-of-range");
		return mwindows[static_cast<int>(type)];
	}

	~Windows()
	{
		for (WINDOW* pwin : mwindows) {
			if (pwin != nullptr)
				::delwin(pwin);
		}
	}
private:
	std::array<WINDOW*, Index(WindowType::size)> mwindows;
};

class Datapoints {
public:
	Datapoints() = default;
	Datapoints(struct libowl_datapoints* dp)
		: mdp(dp)
	{}
	Datapoints(const Datapoints&) = delete;
	Datapoints& operator=(const Datapoints&) = delete;
	Datapoints(Datapoints&& other)
		: mdp(other.mdp)
	{
		other.mdp = nullptr;
	}
	Datapoints& operator=(Datapoints&& other)
	{
		if (mdp != nullptr) {
			libowl_datapoints_free(mdp);
			mdp = nullptr;
		}
		std::swap(mdp, other.mdp);
		return *this;
	}
	~Datapoints()
	{
		if (mdp != nullptr)
			libowl_datapoints_free(mdp);
	}

	const struct libowl_datapoints* cget() const
	{
		return mdp;
	}

	bool update()
	{
		const int r = libowl_datapoints_update(mdp);
		if (r < 0)
			throw std::system_error(-r, std::generic_category(), "Failed updating datapoints");
		return r == 1;
	}

	std::pair<double, double> range() const
	{
		double from {0.0};
		double to {0.0};
		const int r = libowl_datapoints_range(mdp, -1, &from, &to);
		if (r < 0)
			throw std::system_error(-r, std::generic_category(), "Failed reading datapoints range");
		return {from, to};
	}

private:
	struct libowl_datapoints *mdp {nullptr};
};

class Owl {
public:
	Owl(const std::string& path)
	{
		const int r = libowl_open(&mowl, path.c_str(), 0);
		if (r != 0)
			throw std::system_error(-r, std::generic_category(), "Failed opening database");
	}
	Owl(const Owl&) = delete;
	Owl& operator=(const Owl&) = delete;
	Owl(Owl&& other)
		:mowl (other.mowl)
	{
		other.mowl = nullptr;
	}
	Owl& operator=(Owl&& other)
	{
		if (mowl != nullptr) {
			libowl_close(mowl);
			mowl = nullptr;
		}
		std::swap(mowl, other.mowl);
		return *this;
	}
	~Owl()
	{
		if (mowl != nullptr)
			libowl_close(mowl);
	}

	struct libowl* get()
	{
		return mowl;
	}

	Datapoints create_datapoints(int points, double interval, std::vector<struct libowl_filter> filters, int options)
	{
		struct libowl_datapoints *dp {nullptr};
		const int r = libowl_datapoints_create(mowl, &dp, points, interval, filters.data(), filters.size(), options);
		if (r != 0)
			throw std::system_error(-r, std::generic_category(), "Failed creating datapoints");
		return {dp};
	}

private:
	struct libowl *mowl {nullptr};
};

static double process_value(int value, int type)
{
	switch(type) {
	case LIBOWL_SENSOR_TEMP:
	case LIBOWL_SENSOR_VOLTAGE:
	case LIBOWL_SENSOR_CURRENT:
		return (double) value / 1000.0;
	case LIBOWL_SENSOR_RATIO:
		return (double) value / 10000.0;
	case LIBOWL_SENSOR_COUNTER:
		break;
	}
	return (double) value;
}

static const char* gnuplot_yformat(int type)
{
	switch (type) {
	case LIBOWL_SENSOR_TEMP:
		return "%.1fC";
	case LIBOWL_SENSOR_VOLTAGE:
		return "%.1fV";
	case LIBOWL_SENSOR_CURRENT:
		return "%.1fA";
	case LIBOWL_SENSOR_RATIO:
		return "%.1f%%";
	case LIBOWL_SENSOR_COUNTER:
		return "%.0f";
	}
	return "%.1f";
}

class Gnuplot {
public:
	void update(const Datapoints& dp, const Size& max, int yformat)
	{
		int r = 0;
		std::string gnuplot_stdin;

		const struct libowl_datapoints *cdp = dp.cget();

		/* get sensor count */
		const int sensor_count = libowl_datapoints_sensor(cdp, -1, nullptr, nullptr);
		if (sensor_count < 0)
			throw std::system_error(-sensor_count, std::generic_category(), "Failed readings datapoints sensor count");

		/* Add data arrays */
		bool has_min_values {false};
		for (int i = 0; i < sensor_count; ++i) {
			/* retrieve sensor data */
			char *name {nullptr};
			int type {0};
			r = libowl_datapoints_sensor(cdp, i, &name, &type);
			if (r != 0)
				throw std::system_error(-r, std::generic_category(), "Failed readings datapoints sensor");

			/* Add header for gnuplot data */
			gnuplot_stdin += "$Data" + std::to_string(i) + " << EOD\n";

			/* get value count */
			const int value_count = libowl_datapoints_sensor_data(cdp, i, -1, nullptr, nullptr);
			if (value_count < 0)
				throw std::system_error(-value_count, std::generic_category(), "Failed readings datapoints value count");

			if (value_count >= 2)
				has_min_values = true;

			for (int j = 0; j < value_count; ++j) {
				/* Retrieve value data */
				int value {0};
				double epoch {0};
				r = libowl_datapoints_sensor_data(cdp, i, j, &value, &epoch);
				if (r != 0)
					throw std::system_error(-r, std::generic_category(), "Failed readings datapoints value");

				/* append to gnuplot data */
				gnuplot_stdin += std::to_string(epoch) + " " + std::to_string(process_value(value, type)) + "\n";
			}
			/* terminate gnuplot data */
			gnuplot_stdin += "EOD\n";
		}

		/* Add notice if no sensors values are available */
		if (!has_min_values) {
			mbuf = "No data available in selected range";
			return;
		}

		/* Add instructions */
		gnuplot_stdin += "set terminal dumb ansi " + std::to_string(max.x) + "," + std::to_string(max.y * 0.5) + " nofeed\n";
		/* gnuplot recommends default with ansi */
		gnuplot_stdin += "set colorsequence default\n";
		/* remove top and bottom margins, left and right remain auto-calculated (-1) */
		gnuplot_stdin += "set margin -1, -1, 0, 0\n";
		/* Extend min and max y-values by 5 to clearly show full graph */
		gnuplot_stdin += "set offsets 0, 0, 5, 5\n";
		/* Place plot keys outside graph */
		gnuplot_stdin += "set key outside\n";
		/* Hide xtics*/
		gnuplot_stdin += "set format x \"\"\n";
		gnuplot_stdin += "set xtics scale 0 nomirror\n";
		/* ytics only on left side */
		gnuplot_stdin += "set ytics scale 0 nomirror\n";
		/* Add prefix to ylabels (i.e. V for voltage) */
		gnuplot_stdin += std::string("set format y \"") + gnuplot_yformat(yformat) + "\"\n";

		/* Add plots */
		for (int i = 0; i < sensor_count; ++i) {
			/* retrieve sensor data */
			char *name {nullptr};
			int type {0};
			r = libowl_datapoints_sensor(cdp, i, &name, &type);
			if (r != 0)
				throw std::system_error(-r, std::generic_category(), "Failed readings datapoints sensor");

			gnuplot_stdin += i == 0 ? "plot" : ",";
			gnuplot_stdin += " $Data" + std::to_string(i) + " using 1:2 with line title \"" + name + "\"";
		}
		gnuplot_stdin += "\n";

		mbuf = process::run(margs, gnuplot_stdin);
	}

	const std::string& plot() const
	{
		return mbuf;
	}

private:
	std::string mbuf;
	process::Args margs {"/usr/bin/gnuplot", {}};
};

static std::string epoch_to_utcstr(double epoch)
{
	/* date string */
	time_t epoch_t = static_cast<time_t>(epoch);
	struct tm epoch_tm {};
	if (gmtime_r(&epoch_t, &epoch_tm) == nullptr)
		throw std::system_error(errno, std::generic_category(), "Failed gmtime_r");
	std::string out(128, 0);
	size_t written = strftime(out.data(), out.size(), "%Y-%m-%d %H:%M:%S", &epoch_tm);
	if (written == 0)
		throw std::runtime_error("strftime no bytes written to buffer");
	/* get fractional seconds */
	std::array<char, 5> fractionstr;
	/* ensure enough space */
	if (written > out.size() - fractionstr.size())
		throw std::runtime_error("strftime output unexpected");
	double integral {0.0};
	const double fractional = std::modf(epoch, &integral);
	const int r = snprintf(fractionstr.data(), fractionstr.size(), "%.2f", fractional);
	if (r < 0)
		throw std::system_error(errno, std::generic_category(), "Failed snprintf");
	if (static_cast<size_t>(r) >= fractionstr.size())
		throw std::runtime_error("snprintf output truncated");
	/* append to string */
	out[written++] = fractionstr[1];
	out[written++] = fractionstr[2];
	out[written++] = fractionstr[3];
	out.resize(written);
	return out;
}

class Curses {
public:
	enum RangeButton {
		year,
		month,
		week,
		day,
		hour_8,
		hour,
		minute,
	};

	enum TypeButton {
		temp,
		volt,
		curr,
		ratio,
		count,
	};

	enum ButtonRow {
		type1,
		type2,
		range,
	};

	int color_multiplier(int color)
	{
		switch (color) {
		case COLOR_BLACK:
			return 0;
		case COLOR_RED:
			return 1;
		case COLOR_GREEN:
			return 2;
		case COLOR_YELLOW:
			return 3;
		case COLOR_BLUE:
			return 4;
		case COLOR_MAGENTA:
			return 5;
		case COLOR_CYAN:
			return 6;
		case COLOR_WHITE:
			return 7;
		}
		throw std::runtime_error("unsupported color: " + std::to_string(color));
	}

	int color_pair_index(int fg, int bg)
	{
		return (color_multiplier(fg) * 8) + color_multiplier(bg) + 1;
	}

	enum class Flags {
		redraw_footer = 1 << 0,
		redraw_graph1 = 1 << 1,
		redraw_graph2 = 1 << 2,
		redraw_all    = redraw_footer | redraw_graph1 | redraw_graph2,
		update_data1 = 1 << 3,
		update_data2 = 1 << 4,
		update_all   = update_data1 | update_data2,
	};

	const char* rangebutton_string(int button)
	{
		switch (button) {
		case RangeButton::year:
			return "YEAR";
		case RangeButton::month:
			return "MONTH";
		case RangeButton::week:
			return "WEEK";
		case RangeButton::day:
			return "DAY";
		case RangeButton::hour_8:
			return "8-HOUR";
		case RangeButton::hour:
			return "HOUR";
		case RangeButton::minute:
			return "MINUTE";
		}
		return "INVAL";
	}

	double rangebutton_to_interval(int button, int points)
	{
		switch (button) {
		case RangeButton::year:
			return 60.0 * 60.0 * 24.0 * 365.0 / points;
		case RangeButton::month:
			return 60.0 * 60.0 * 24.0 * 30.0 / points;
		case RangeButton::week:
			return 60.0 * 60.0 * 24.0 * 7.0 / points;
		case RangeButton::day:
			return 60.0 * 60.0 * 24.0 / points;
		case RangeButton::hour_8:
			return 60.0 * 60.0 * 8.0 / points;
		case RangeButton::hour:
			return 60.0 * 60.0 / points;
		case RangeButton::minute:
			return 60.0 / points;
		}
		throw std::runtime_error("Invalid button for range: " + std::to_string(button));
	}

	const char* typebutton_string(int button)
	{
		switch (button) {
		case TypeButton::temp:
			return "C";
		case TypeButton::volt:
			return "V";
		case TypeButton::curr:
			return "A";
		case TypeButton::ratio:
			return "%";
		case TypeButton::count:
			return "N";
		}
		return "?";
	}

	int typebutton_to_type(int button)
	{
		switch (button) {
		case TypeButton::temp:
			return LIBOWL_SENSOR_TEMP;
		case TypeButton::volt:
			return LIBOWL_SENSOR_VOLTAGE;
		case TypeButton::curr:
			return LIBOWL_SENSOR_CURRENT;
		case TypeButton::ratio:
			return LIBOWL_SENSOR_RATIO;
		case TypeButton::count:
			return LIBOWL_SENSOR_COUNTER;
		}
		throw std::runtime_error("Invalid button for type: " + std::to_string(button));
	}

	Curses(Owl owl)
		: mowl(std::move(owl)), mstdscr(::initscr()), mwin(ncurses::window::size(mstdscr))
	{
		/* mandatory refresh call after initscr() */
		::refresh();
		/* disable line buffering */
		::cbreak();
		/* hide cursor */
		::curs_set(0);
		/* do not echo input characters */
		::noecho();

		/* enable color mode if possible */
		if (::has_colors()) {
			::start_color();
			constexpr std::array<int, 8> colors {COLOR_BLACK, COLOR_RED, COLOR_GREEN, COLOR_YELLOW,
										COLOR_BLUE, COLOR_MAGENTA, COLOR_CYAN, COLOR_WHITE};
			for (int fg : colors) {
				for (int bg : colors)
					::init_pair(color_pair_index(fg, bg), fg, bg);
			}
		}
	}

	~Curses()
	{
		::endwin();
	}

	void refresh_footer()
	{
		/* clear window content */
		::wclear(mwin[WindowType::footer]);
		/* get maximum size */

		/* top row has graph1 controls */
		::wmove(mwin[WindowType::footer], 0, 10);
		::wprintw(mwin[WindowType::footer], "top graph type: ");
		for (int i = TypeButton::temp; i < TypeButton::count + 1; ++i) {
			int attr {0};
			if (mrow == ButtonRow::type1 && i == mtype1_sel && i == mtype1_pos)
				attr = COLOR_PAIR(color_pair_index(COLOR_BLUE, COLOR_MAGENTA)) | A_BOLD;
			else if (i == mtype1_sel)
				attr = COLOR_PAIR(color_pair_index(COLOR_BLUE, COLOR_MAGENTA));
			else if (mrow == ButtonRow::type1 && i == mtype1_pos)
				attr = COLOR_PAIR(color_pair_index(COLOR_MAGENTA, COLOR_BLACK)) | A_BOLD;
			else
				attr = COLOR_PAIR(color_pair_index(COLOR_BLUE, COLOR_BLACK));
			::wprintw(mwin[WindowType::footer], " ");
			::wattron(mwin[WindowType::footer], attr);
			::wprintw(mwin[WindowType::footer], "%s", typebutton_string(i));
			::wattroff(mwin[WindowType::footer], attr);
			::wprintw(mwin[WindowType::footer], " ");
		}

		/* middle row has graph2 controls */
		::wmove(mwin[WindowType::footer], 1, 10);
		::wprintw(mwin[WindowType::footer], "bot graph type: ");
		for (int i = TypeButton::temp; i < TypeButton::count + 1; ++i) {
			int attr {0};
			if (mrow == ButtonRow::type2 && i == mtype2_sel && i == mtype2_pos)
				attr = COLOR_PAIR(color_pair_index(COLOR_BLUE, COLOR_MAGENTA)) | A_BOLD;
			else if (i == mtype2_sel)
				attr = COLOR_PAIR(color_pair_index(COLOR_BLUE, COLOR_MAGENTA));
			else if (mrow == ButtonRow::type2 && i == mtype2_pos)
				attr = COLOR_PAIR(color_pair_index(COLOR_MAGENTA, COLOR_BLACK)) | A_BOLD;
			else
				attr = COLOR_PAIR(color_pair_index(COLOR_BLUE, COLOR_BLACK));
			::wprintw(mwin[WindowType::footer], " ");
			::wattron(mwin[WindowType::footer], attr);
			::wprintw(mwin[WindowType::footer], "%s", typebutton_string(i));
			::wattroff(mwin[WindowType::footer], attr);
			::wprintw(mwin[WindowType::footer], " ");
		}

		/* bottom row has data range */
		::wmove(mwin[WindowType::footer], 2, 10);
		::wprintw(mwin[WindowType::footer], "data range: ");
		for (int i = RangeButton::year; i < RangeButton::minute + 1; ++i) {
			int attr {0};
			if (mrow == ButtonRow::range && i == mrange_sel && i == mrange_pos)
				attr = COLOR_PAIR(color_pair_index(COLOR_BLUE, COLOR_MAGENTA)) | A_BOLD;
			else if (i == mrange_sel)
				attr = COLOR_PAIR(color_pair_index(COLOR_BLUE, COLOR_MAGENTA));
			else if (mrow == ButtonRow::range && i == mrange_pos)
				attr = COLOR_PAIR(color_pair_index(COLOR_MAGENTA, COLOR_BLACK)) | A_BOLD;
			else
				attr = COLOR_PAIR(color_pair_index(COLOR_BLUE, COLOR_BLACK));
			::wprintw(mwin[WindowType::footer], " ");
			::wattron(mwin[WindowType::footer], attr);
			::wprintw(mwin[WindowType::footer], "%s", rangebutton_string(i));
			::wattroff(mwin[WindowType::footer], attr);
			::wprintw(mwin[WindowType::footer], " ");
		}
		/* add akkodis to bottom right */
		::mvwprintw(mwin[WindowType::footer], 2, -1, "Akkodis Edge");
		/* output */
		::wrefresh(mwin[WindowType::footer]);
	}

	void handle_input()
	{
		int new_range_pos {mrange_pos};
		int new_range_sel {mrange_sel};
		int new_type1_pos {mtype1_pos};
		int new_type1_sel {mtype1_sel};
		int new_type2_pos {mtype2_pos};
		int new_type2_sel {mtype2_sel};
		int new_row {mrow};

		bool resize {false};

		while (true) {
			const int c = wgetch(mwin[WindowType::footer]);
			if (c == ERR)
				break;

			switch (c) {
			case KEY_LEFT:
				switch  (new_row) {
				case ButtonRow::type1:
					if (new_type1_pos > TypeButton::temp)
						new_type1_pos--;
					break;
				case ButtonRow::type2:
					if (new_type2_pos > TypeButton::temp)
						new_type2_pos--;
					break;
				case ButtonRow::range:
					if (new_range_pos > RangeButton::year)
						new_range_pos--;
					break;
				}
				break;
			case KEY_RIGHT:
				switch  (new_row) {
				case ButtonRow::type1:
					if (new_type1_pos < TypeButton::count)
						new_type1_pos++;
					break;
				case ButtonRow::type2:
					if (new_type2_pos < TypeButton::count)
						new_type2_pos++;
					break;
				case ButtonRow::range:
					if (new_range_pos < RangeButton::minute)
						new_range_pos++;
					break;
				}
				break;
			case KEY_UP:
				if (new_row > ButtonRow::type1)
					new_row--;
				break;
			case KEY_DOWN:
				if (new_row < ButtonRow::range)
					new_row++;
				break;
			case ' ':
				switch (new_row) {
				case ButtonRow::type1:
					new_type1_sel = new_type1_pos;
					break;
				case ButtonRow::type2:
					new_type2_sel = new_type2_pos;
					break;
				case ButtonRow::range:
					new_range_sel = new_range_pos;
					break;
				}
				break;
			case KEY_RESIZE:
				resize = true;
				break;
			}
		}

		/* check whether to redraw footer */
		if (new_range_pos != mrange_pos || new_range_sel != mrange_sel
			|| new_type1_pos != mtype1_pos || new_type1_sel != mtype1_sel
			|| new_type2_pos != mtype2_pos || new_type2_sel != mtype2_sel
			|| new_row != mrow)
			mflags |= Flags::redraw_footer;

		/* check whether data range has changed */
		if (new_range_sel != mrange_sel)
			mflags |= Flags::update_all;
		/* check whether types have changes */
		if (new_type1_sel != mtype1_sel)
			mflags |= Flags::update_data1;
		if (new_type2_sel != mtype2_sel)
			mflags |= Flags::update_data2;

		mrange_pos = new_range_pos;
		mrange_sel = new_range_sel;
		mtype1_pos = new_type1_pos;
		mtype1_sel = new_type1_sel;
		mtype2_pos = new_type2_pos;
		mtype2_sel = new_type2_sel;
		mrow = new_row;

		/* resize screen and redraw all */
		if (resize) {
			mwin.resize(ncurses::window::size(mstdscr));
			mflags |= Flags::redraw_all;
		}
	}

	void refresh_info(WINDOW* win, const Datapoints& dp)
	{
		const auto max = ncurses::window::size(win);
		auto [from, to] = dp.range();
		const std::string from_str = epoch_to_utcstr(from);
		const std::string to_str = epoch_to_utcstr(to);
		::wclear(win);
		::mvwprintw(win, 0, 0, "%s", from_str.c_str());
		::mvwprintw(win, 0, max.x - to_str.size(), "%s", to_str.c_str());
		::wrefresh(win);
	}

	bool consume_ansi_escape_sequence(std::vector<int>& tokens, std::string_view& sv)
	{
		if (sv.front() != 0x1b)
			return false;
		sv.remove_prefix(1);
		if (sv.front() != '[')
			return false;
		sv.remove_prefix(1);

		tokens.clear();
		std::string token;

		while (!sv.empty()) {
			const char c = sv.front();
			sv.remove_prefix(1);
			switch (c) {
			case 'm':
			case ';':
				if (!token.empty())
					tokens.push_back(std::stoi(token));
				token.clear();
				if (c == 'm')
					return true;
				break;
			case ' ': /* skip space */
				break;
			case '0':
			case '1':
			case '2':
			case '3':
			case '4':
			case '5':
			case '6':
			case '7':
			case '8':
			case '9':
				//if (token.size() > 2)
				//	return false;
				token.push_back(c);
				break;
			default:
				throw std::runtime_error("ansi token error");
				return false;
			}
		}
		return false;
	}

	void refresh_graph(WINDOW* win, const std::string& input)
	{

		::wclear(win);
		::wmove(win, 0, 0);

		std::string_view sv(input);
		std::vector<int> tokens;

		/* remove first linefeed */
		if (!sv.empty() && sv.front() == '\f')
			sv.remove_prefix(1);

		int attr = A_NORMAL;
		int fg = COLOR_WHITE;
		int bg = COLOR_BLACK;

		while (!sv.empty()) {
			if (consume_ansi_escape_sequence(tokens, sv)) {
					int next_fg = fg;
					int next_bg = bg;
					int next_attr = attr;
				for (auto it = tokens.begin(); it != tokens.end(); ++it) {
					switch (*it) {
					case 0:		next_attr = A_NORMAL; break;
					case 1:		next_attr |= A_BOLD; break;
					case 22:	next_attr &= ~(A_BOLD); break;
					case 3:		next_attr |= A_ITALIC; break;
					case 23:	next_attr &= ~(A_ITALIC); break;
					case 30:	next_fg = COLOR_BLACK; break;
					case 31:	next_fg = COLOR_RED; break;
					case 32:	next_fg = COLOR_GREEN; break;
					case 33:	next_fg = COLOR_YELLOW; break;
					case 34:	next_fg = COLOR_BLUE; break;
					case 35:	next_fg = COLOR_MAGENTA; break;
					case 36:	next_fg = COLOR_CYAN; break;
					case 37:
					case 39:	next_fg = COLOR_WHITE; break;
					case 38:
						/* foreground rgb or palette */
						throw std::runtime_error("fg colour palette/rgb not supported");
					case 40:
					case 49:	next_bg = COLOR_BLACK; break;
					case 41:	next_bg = COLOR_RED; break;
					case 42:	next_bg = COLOR_GREEN; break;
					case 43:	next_bg = COLOR_YELLOW; break;
					case 44:	next_bg = COLOR_BLUE; break;
					case 45:	next_bg = COLOR_MAGENTA; break;
					case 46:	next_bg = COLOR_CYAN; break;
					case 47:	next_bg = COLOR_WHITE; break;
					case 48:
						/* background rgb or palette */
						throw std::runtime_error("bg colour palette/rgb not supported");
					default:
						throw std::runtime_error("unknown token: " + std::to_string(*it));
					}
				}
				/* apply unless no change */
				if (next_fg != fg || next_bg != bg || next_attr != attr) {
					fg = next_fg;
					bg = next_bg;
					attr = next_attr;
					::wattron(win, attr | COLOR_PAIR(color_pair_index(fg, bg)));
				}
			}
			else {
				if (sv.empty())
					break;
				::waddnstr(win, &sv.front(), 1);
				sv.remove_prefix(1);
			}
		}

		::wrefresh(win);
	}

	void operate()
	{
		handle_input();

		if ((mflags & Flags::update_data1) == Flags::update_data1) {
			const int points {100};
			const double interval = rangebutton_to_interval(mrange_sel, points);
			std::vector<struct libowl_filter> filters(1);
			const int r = libowl_filter_type(&filters.at(0), LIBOWL_OP_EQUAL, typebutton_to_type(mtype1_sel));
			if (r != 0)
				throw std::system_error(-r, std::generic_category(), "Failed creating filter");
			mdp_graph1 = mowl.create_datapoints(points, interval, filters, LIBOWL_DATAPOINTS_AVG);
			mflags &= ~(Flags::update_data1);
			mflags |= Flags::redraw_graph1;
		}

		if ((mflags & Flags::update_data2) == Flags::update_data2) {
			const int points {100};
			const double interval = rangebutton_to_interval(mrange_sel, points);
			std::vector<struct libowl_filter> filters(1);
			const int r = libowl_filter_type(&filters.at(0), LIBOWL_OP_EQUAL, typebutton_to_type(mtype2_sel));
			if (r != 0)
				throw std::system_error(-r, std::generic_category(), "Failed creating filter");
			mdp_graph2 = mowl.create_datapoints(points, interval, filters, LIBOWL_DATAPOINTS_AVG);
			mflags &= ~(Flags::update_data2);
			mflags |= Flags::redraw_graph2;
		}

		/* check if datapoints have updates and redraw graph if yes */
		if (mdp_graph1.update())
			mflags |= Flags::redraw_graph1;
		if (mdp_graph2.update())
			mflags |= Flags::redraw_graph2;

		/* redraw if needed */
		if ((mflags & Flags::redraw_graph1) == Flags::redraw_graph1) {
			mgnuplot_graph1.update(mdp_graph1, ncurses::window::size(mwin[WindowType::graph1]), typebutton_to_type(mtype1_sel));
			refresh_graph(mwin[WindowType::graph1], mgnuplot_graph1.plot());
			refresh_info(mwin[WindowType::graph1_info], mdp_graph1);
			mflags &= ~(Flags::redraw_graph1);
		}
		if ((mflags & Flags::redraw_graph2) == Flags::redraw_graph2) {
			mgnuplot_graph2.update(mdp_graph2, ncurses::window::size(mwin[WindowType::graph2]), typebutton_to_type(mtype2_sel));
			refresh_graph(mwin[WindowType::graph2], mgnuplot_graph2.plot());
			refresh_info(mwin[WindowType::graph2_info], mdp_graph2);
			mflags &= ~(Flags::redraw_graph2);
		}
		if ((mflags & Flags::redraw_footer) == Flags::redraw_footer) {
			refresh_footer();
			mflags &= ~(Flags::redraw_footer);
		}
	}

private:
	Owl mowl;
	Datapoints mdp_graph1;
	Gnuplot mgnuplot_graph1;
	Datapoints mdp_graph2;
	Gnuplot mgnuplot_graph2;
	WINDOW *mstdscr;
	Windows mwin;
	int mrange_sel {RangeButton::hour};
	int mrange_pos {RangeButton::hour};
	int mtype1_sel {TypeButton::temp};
	int mtype1_pos {TypeButton::temp};
	int mtype2_sel {TypeButton::ratio};
	int mtype2_pos {TypeButton::ratio};
	int mrow {ButtonRow::range};
	Flags mflags {Flags::redraw_all | Flags::update_all};
};

int main(int argc, char *argv[])
{
	Config config;

	try {
		/* Parse arguments */
		std::vector<std::string_view> sv_args(argv, argv + argc);
		std::span<std::string_view> args {sv_args.begin(), sv_args.end()};

		/* Skip first argument, which is our name */
		auto it = args.begin();
		it++;
		for (auto end = args.end(); it != end; it++) {
			if (*it == "-d" || *it == "--database") {
				it++;
				if (it == args.end())
					throw std::invalid_argument("invalid argument --database");
				config.database = *it;
			}
			else if (*it == "--dump") {
				config.dump = true;

			}
			else if (*it == "-h" || *it == "--help") {
				print_usage();
				return EXIT_FAILURE;
			}
			else {
				throw std::invalid_argument("invalid argument");
			}
		}

		if (config.database.empty())
			throw std::invalid_argument("Missing mandatory argument --database");

		if (config.dump) {
			Owl owl(config.database);
			std::vector<struct libowl_sensor_data> data(500);
			int r = 0;
			int64_t last_index = 0;

			std::cout << "\"utcdate\",\"epoch\",\"name\",\"type\",\"value\"\n";

			while (true) {
				struct libowl_filter filter;
				r = libowl_filter_index(&filter, LIBOWL_OP_GREATER_THAN, last_index);
				if (r != 0)
					throw std::system_error(-r, std::generic_category(), "Failed creating filter");

				r = libowl_read(owl.get(), nullptr, 0, &filter, 1, data.data(), data.size());
				if (r < 0)
					throw std::system_error(-r, std::generic_category(), "Failed reading database");

				for (int i = 0; i < r; ++i) {
					if (data[i].index > last_index)
						last_index = data[i].index;
					printf("\"%s\",\"%.2f\",\"%s\",\"%s\",\"%d\"\n", epoch_to_utcstr(data[i].epoch).c_str(),
							data[i].epoch, data[i].name, libowl_sensor_type_str(data[i].type), data[i].value);
					libowl_sensor_data_free(&data[i]);
				}
				if (static_cast<size_t>(r) < data.size())
					break; /* done */
			}
			return 0;
		}

		Curses curses(Owl(config.database));
		while (1) {
			curses.operate();
			usleep(100000);
		}

		return 0;
	}
	catch (const std::system_error& e) {
		std::cerr << "[" << e.code() << "] " << e.what() << "\n";
		return e.code().value() == 0 ? EXIT_FAILURE : e.code().value();
	}
	catch (const std::invalid_argument& e) {
		std::cerr << "invalid argument: " << e.what() << "\n";
		return EINVAL;
	}
	catch (const std::exception& e) {
		std::cerr << e.what() << "\n";
		return EXIT_FAILURE;
	}
	catch (...) {
		std::cerr << "unknown exception\n";
		return EXIT_FAILURE;
	}
}
