#pragma once
#include "screen.h"

#include <set>

// What each operating system provides for screen.h. screen.cpp holds the parts that do not depend on it.
namespace llm::screen::backend {

struct image {
    int w = 0, h = 0;
    std::vector<uint8_t> bgra;  // top-down
};

std::vector<window> list(bool include_minimized);
bool exists(uint64_t id);
window info(uint64_t id);  // throws error when the window is gone
std::vector<monitor> monitors();
region desktop();  // the box around all monitors

image grab_window(uint64_t id);
image grab_screen(int x, int y, int w, int h);

// Process ids of this program and the processes that started it, up to the desktop shell.
std::set<long> own_pids();
// This program's own terminal window, or 0.
uint64_t own_terminal();

bool focus(uint64_t id);
void show(uint64_t id, const std::string & how);  // "restore", "minimize", "maximize"
bool close(uint64_t id, double wait_s);
void move(uint64_t id, int x, int y);
void resize(uint64_t id, int w, int h);

void key(const window & w, const std::string & combo);
void type_text(const window & w, const std::string & text);
void click(const window & w, int x, int y, const std::string & button, bool twice);
void scroll(const window & w, int notches, int x, int y);

std::vector<control> controls(const window & w, int max_items);
std::string press(const window & w, const std::string & name, int index);

}  // namespace llm::screen::backend
