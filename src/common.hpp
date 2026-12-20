#pragma once
// Sweeks — MCP RAG server (BM25 + chunking + persistence)
// One translation unit: main.cpp includes the headers below in this order.

#include <iostream>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>
#include <map>
#include <set>
#include <deque>
#include <unordered_map>
#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstring>
#include <cstdio>
#include <cstdlib>
#include <csignal>
#include <ctime>
#include <chrono>
#include <exception>
#include <mutex>
#include <thread>
#include <condition_variable>
#include <atomic>
#include <random>
#include <iomanip>
#include <filesystem>
#include <unistd.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <termios.h>
#include <sys/wait.h>
#include <cerrno>
#include <regex>
#include <nlohmann/json.hpp>
#include <httplib.h>
#include "extract.hpp"

using json = nlohmann::json;
namespace fs = std::filesystem;

static constexpr const char* SWEEKS_VERSION = "0.7.0";
static constexpr size_t      CHUNK_SIZE     = 800;   // bytes
static constexpr size_t      CHUNK_OVERLAP  = 100;   // bytes
static constexpr size_t      MAX_FILE_READ  = 10 * 1024 * 1024; // 10 MB
