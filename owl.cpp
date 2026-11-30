#include <iostream>
#include <algorithm>
#include <vector>
#include <array>
#include <span>
#include <string>
#include <string_view>
#include <unistd.h>
#include <ncurses.h>
#include <cstdio>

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
		<< "\n"
		<< "Return values:\n"
		<< "  0 if OK\n";
}

struct Config {
	std::string database;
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

class Curses {
public:
	enum Button {
		year,
		month,
		week,
		day,
		hour,
		minute,
	};

	enum Color {
		button = 1,
		pos,
		selected,
	};

	enum class Flags {
		dirty_footer = 1 << 0,
		dirty_graph1 = 1 << 1,
		dirty_graph2 = 1 << 2,
		dirty_all    = dirty_footer | dirty_graph1 | dirty_graph2,
	};

	const char* button_string(int button)
	{
		switch (button) {
		case Button::year:
			return "YEAR";
		case Button::month:
			return "MONTH";
		case Button::week:
			return "WEEK";
		case Button::day:
			return "DAY";
		case Button::hour:
			return "HOUR";
		case Button::minute:
			return "MINUTE";
		}
		return "INVAL";
	}

	Curses()
		: mstdscr(::initscr()), mwin(ncurses::window::size(mstdscr))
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
		if (has_colors()) {
			start_color();
			init_pair(Color::button, COLOR_BLUE, COLOR_BLACK);
			init_pair(Color::pos, COLOR_MAGENTA, COLOR_BLACK);
			init_pair(Color::selected, COLOR_BLUE, COLOR_MAGENTA);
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
		Size max = ncurses::window::size(mwin[WindowType::footer]);
		/* Move cursor to middle row, positioned to print
		 * all buttons to roughly middle of screen */
		::wmove(mwin[WindowType::footer], 1, (max.x / 2) - 20);
		/* print all buttons */
		for (int i = Button::year; i < Button::minute + 1; ++i) {
			int attr {0};
			if (i == msel && i == mpos)
				attr = COLOR_PAIR(Color::selected) | A_BOLD;
			else if (i == msel)
				attr = COLOR_PAIR(Color::selected);
			else if (i == mpos)
				attr = COLOR_PAIR(Color::pos) | A_BOLD;
			else
				attr = COLOR_PAIR(Color::button);
			::wprintw(mwin[WindowType::footer], " ");
			::wattron(mwin[WindowType::footer], attr);
			::wprintw(mwin[WindowType::footer], "%s", button_string(i));
			::wattroff(mwin[WindowType::footer], attr);
			::wprintw(mwin[WindowType::footer], " ");
		}
		/* add akkodis to bottom left */
		::mvwprintw(mwin[WindowType::footer], 2, 0, "Akkodis Edge");
		/* output */
		::wrefresh(mwin[WindowType::footer]);
	}

	void handle_input()
	{
		int new_pos {mpos};
		int new_sel {msel};
		bool resize {false};

		while (true) {
			const int c = wgetch(mwin[WindowType::footer]);
			if (c == ERR)
				break;

			switch (c) {
			case KEY_LEFT:
				if (new_pos > Button::year)
					new_pos--;
				break;
			case KEY_RIGHT:
				if (new_pos < Button::minute)
					new_pos++;
				break;
			case ' ':
				new_sel = new_pos;
				break;
			case KEY_RESIZE:
				resize = true;
				break;
			}
		}

		/* check whether to redraw footer */
		if (new_pos != mpos || new_sel != msel)
			mflags |= Flags::dirty_footer;
		mpos = new_pos;
		msel = new_sel;

		/* resize screen and redraw all */
		if (resize) {
			mwin.resize(ncurses::window::size(mstdscr));
			mflags |= Flags::dirty_all;
		}
	}

	void operate()
	{
		handle_input();

		if ((mflags & Flags::dirty_graph1) == Flags::dirty_graph1) {
			::wclear(mwin[WindowType::graph1]);
			::wprintw(mwin[WindowType::graph1], "graph1");
			::wrefresh(mwin[WindowType::graph1]);
			::wclear(mwin[WindowType::graph1_info]);
			::wprintw(mwin[WindowType::graph1_info], "graph1_info");
			::wrefresh(mwin[WindowType::graph1_info]);
			mflags &= ~(Flags::dirty_graph1);
		}
		if ((mflags & Flags::dirty_graph2) == Flags::dirty_graph2) {
			::wclear(mwin[WindowType::graph2]);
			::wprintw(mwin[WindowType::graph2], "graph2");
			::wrefresh(mwin[WindowType::graph2]);
			::wclear(mwin[WindowType::graph2_info]);
			::wprintw(mwin[WindowType::graph2_info], "graph2_info");
			::wrefresh(mwin[WindowType::graph2_info]);
			mflags &= ~(Flags::dirty_graph2);
		}
		if ((mflags & Flags::dirty_footer) == Flags::dirty_footer) {
			refresh_footer();
			mflags &= ~(Flags::dirty_footer);
		}
	}

private:
	WINDOW *mstdscr;
	Windows mwin;
	int msel {Button::hour};
	int mpos {Button::hour};
	Flags mflags {Flags::dirty_all};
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

		Curses curses;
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
