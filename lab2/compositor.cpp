#define _CRT_SECURE_NO_WARNINGS

#include <algorithm>
#include <chrono>
#include <charconv>
#include <ctime>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <mutex>
#include <limits>
#include <optional>
#include <utility>
#include <sstream>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>
#include <locale.h>
using Clock = std::chrono::steady_clock;

struct Rect {
    int x = 0;
    int y = 0;
    int width = 0;
    int height = 0;
    unsigned char r = 0;
    unsigned char g = 0;
    unsigned char b = 0;
    int priority = 0;
};

struct Pixel {
    unsigned char r = 0;
    unsigned char g = 0;
    unsigned char b = 0;
    int priority = 0;
    int owner = -1;
};

std::size_t PixelCount(int width, int height) {
    if (width <= 0 || height <= 0) throw std::invalid_argument("Размер холста должен быть положительным");
    const auto columns = static_cast<std::size_t>(width);
    const auto rows = static_cast<std::size_t>(height);
    if (columns > std::vector<Pixel>().max_size() / rows)
        throw std::length_error("Холст слишком велик");
    return columns * rows;
}

struct Canvas {
    int width = 0;
    int height = 0;
    std::vector<Pixel> pixels;

    Canvas(int w, int h, unsigned char r, unsigned char g, unsigned char b)
        : width(w), height(h),
        pixels(PixelCount(w, h)) {
        for (Pixel& p : pixels) {
            p.r = r;
            p.g = g;
            p.b = b;
        }
    }
};

enum class Mode { Single, NoLock, Mutex };

std::string AskText(const std::string& question) {
    std::cout << question << ": ";
    std::string line;
    if (!std::getline(std::cin, line)) {
        throw std::runtime_error("ввод прерван");
    }
    return line;
}

int AskInt(const std::string& question, int min, int max) {
    while (true) {
        std::string text = AskText(question + " (от " + std::to_string(min) +
            " до " + std::to_string(max) + ")");
        try {
            std::size_t used = 0;
            int value = std::stoi(text, &used);
            if (used == text.size() && value >= min && value <= max) {
                return value;
            }
        }
        catch (const std::exception&) {

        }
        std::cout << "  Неверно. Введите целое число от " << min << " до " << max << ".\n";
    }
}

unsigned char AskColor(const std::string& name) {
    return static_cast<unsigned char>(AskInt(name, 0, 255));
}

Mode AskMode() {
    while (true) {
        std::string text = AskText("Режим: single / nolock / mutex");
        if (text == "single") return Mode::Single;
        if (text == "nolock") return Mode::NoLock;
        if (text == "mutex") return Mode::Mutex;
        std::cout << "  Неверно. Введите одно из слов: single, nolock, mutex.\n";
    }
}

Rect AskRect(int number) {
    std::cout << "\nПрямоугольник #" << number << "\n";
    Rect rect;
    rect.x = AskInt("  X левого верхнего угла", std::numeric_limits<int>::min(), std::numeric_limits<int>::max());
    rect.y = AskInt("  Y левого верхнего угла", std::numeric_limits<int>::min(), std::numeric_limits<int>::max());
    rect.width = AskInt("  ширина", 1, std::numeric_limits<int>::max());
    rect.height = AskInt("  высота", 1, std::numeric_limits<int>::max());
    rect.r = AskColor("  R (красный)");
    rect.g = AskColor("  G (зелёный)");
    rect.b = AskColor("  B (синий)");
    rect.priority = AskInt("  приоритет", std::numeric_limits<int>::min(), std::numeric_limits<int>::max());
    return rect;
}

std::string NowText() {
    std::time_t now = std::time(nullptr);
    std::ostringstream text;
    text << std::put_time(std::localtime(&now), "%Y-%m-%d %H:%M:%S");
    return text.str();
}

void Log(const std::string& text) {
    std::cout << text << std::endl;
}

double MsSince(Clock::time_point from) {
    return std::chrono::duration<double, std::milli>(Clock::now() - from).count();
}

std::string ModeName(Mode mode) {
    switch (mode) {
    case Mode::Single: return "single (без потоков)";
    case Mode::NoLock: return "nolock (потоки без блокировок)";
    case Mode::Mutex:  return "mutex (потоки с блокировками)";
    }
    return "неизвестно";
}

bool Wins(const Pixel& p, const Rect& rect, int index) {
    if (p.owner < 0) {
        return true;
    }
    if (rect.priority != p.priority) {
        return rect.priority > p.priority;
    }
    return index > p.owner;
}

void PaintRect(Canvas& canvas, const Rect& rect, int index, Mode mode,
    std::vector<std::mutex>& row_locks) {

    long long x_begin = std::max<long long>(0, rect.x);
    long long x_end = std::min<long long>(canvas.width, static_cast<long long>(rect.x) + rect.width);
    long long y_begin = std::max<long long>(0, rect.y);
    long long y_end = std::min<long long>(canvas.height, static_cast<long long>(rect.y) + rect.height);

    for (long long y = y_begin; y < y_end; ++y) {

        std::unique_lock<std::mutex> lock(row_locks[static_cast<std::size_t>(y)], std::defer_lock);
        if (mode == Mode::Mutex) {
            lock.lock();
        }

        for (long long x = x_begin; x < x_end; ++x) {
            Pixel& p = canvas.pixels[static_cast<std::size_t>(y * canvas.width + x)];
            // В nolock намеренно отсутствует защита общего изменяемого пикселя.
            if (Wins(p, rect, index)) {
                p.r = rect.r;
                p.g = rect.g;
                p.b = rect.b;
                p.priority = rect.priority;
                p.owner = index;
            }
        }
    }
}

void PaintAll(Canvas& canvas, const std::vector<Rect>& rects, Mode mode, int threads) {

    std::vector<std::mutex> row_locks(static_cast<std::size_t>(canvas.height));

    if (mode == Mode::Single) {
        for (std::size_t i = 0; i < rects.size(); ++i) {
            PaintRect(canvas, rects[i], static_cast<int>(i), mode, row_locks);
        }
        return;
    }

    std::vector<std::jthread> pool;
    for (int t = 0; t < threads; ++t) {

        pool.emplace_back([&, t]() {
            for (std::size_t i = static_cast<std::size_t>(t); i < rects.size();
                i += static_cast<std::size_t>(threads)) {
                PaintRect(canvas, rects[i], static_cast<int>(i), mode, row_locks);
            }
            });
    }
    for (std::jthread& worker : pool) {
        worker.join();
    }
}

void SavePpm(const Canvas& canvas, const std::string& path) {
    std::ofstream file(path, std::ios::binary);
    if (!file) {
        throw std::runtime_error("не удалось создать файл: " + path);
    }

    file << "P6\n" << canvas.width << " " << canvas.height << "\n255\n";
    for (const Pixel& p : canvas.pixels) {
        file.put(static_cast<char>(p.r));
        file.put(static_cast<char>(p.g));
        file.put(static_cast<char>(p.b));
    }
    file.close();
    if (!file) throw std::runtime_error("Не удалось записать файл: " + path);
}

unsigned long long Checksum(const Canvas& canvas) {
    unsigned long long hash = 0;
    for (const Pixel& p : canvas.pixels) {
        hash = hash * 131 + p.r;
        hash = hash * 131 + p.g;
        hash = hash * 131 + p.b;
    }
    return hash;
}

Mode ParseMode(const std::string& value) {
    if (value == "single") return Mode::Single;
    if (value == "nolock") return Mode::NoLock;
    if (value == "mutex") return Mode::Mutex;
    throw std::invalid_argument("Режим должен быть single, nolock или mutex");
}

int ReadInt(std::istream& input, const char* field, int minimum, int maximum) {
    std::string token;
    if (!(input >> token)) throw std::runtime_error(std::string("Нет значения: ") + field);
    int value{};
    const auto parsed = std::from_chars(token.data(), token.data() + token.size(), value);
    if (parsed.ec != std::errc{} || parsed.ptr != token.data() + token.size() ||
        value < minimum || value > maximum)
        throw std::runtime_error(std::string("Неверное значение: ") + field + " (" + token + ")");
    return value;
}

std::vector<Rect> LoadRectangles(const std::string& path) {
    std::ifstream input(path);
    if (!input) throw std::runtime_error("Не удалось открыть список: " + path);
    constexpr int min_int = std::numeric_limits<int>::min();
    constexpr int max_int = std::numeric_limits<int>::max();
    std::vector<Rect> result;
    std::string line;
    std::size_t line_number = 0;
    while (std::getline(input, line)) {
        ++line_number;
        const auto first = line.find_first_not_of(" \t\r");
        if (first == std::string::npos || line[first] == '#') continue;
        try {
            std::istringstream row(line);
            Rect rect;
            rect.x = ReadInt(row, "x", min_int, max_int);
            rect.y = ReadInt(row, "y", min_int, max_int);
            rect.width = ReadInt(row, "width", 1, max_int);
            rect.height = ReadInt(row, "height", 1, max_int);
            rect.r = static_cast<unsigned char>(ReadInt(row, "R", 0, 255));
            rect.g = static_cast<unsigned char>(ReadInt(row, "G", 0, 255));
            rect.b = static_cast<unsigned char>(ReadInt(row, "B", 0, 255));
            rect.priority = ReadInt(row, "priority", min_int, max_int);
            std::string extra;
            if (row >> extra && extra.front() != '#') throw std::runtime_error("лишнее поле");
            if (result.size() == static_cast<std::size_t>(max_int))
                throw std::runtime_error("слишком много прямоугольников");
            result.push_back(rect);
        } catch (const std::exception& e) {
            throw std::runtime_error(path + ":" + std::to_string(line_number) + ": " + e.what());
        }
    }
    if (input.bad()) throw std::runtime_error("Ошибка чтения: " + path);
    return result;
}

const Pixel& PixelAt(const Canvas& canvas, int x, int y) {
    if (x < 0 || y < 0 || x >= canvas.width || y >= canvas.height)
        throw std::out_of_range("Координаты пикселя вне холста");
    const auto index = static_cast<std::size_t>(y) * canvas.width + x;
    return canvas.pixels.at(index);
}

struct RenderConfig {
    int width = 0, height = 0;
    unsigned char r = 0, g = 0, b = 0;
    std::vector<Rect> rectangles;
    std::string output;
    Mode mode = Mode::Single;
    int threads = 1;
    std::optional<std::pair<int, int>> query;
};

int ParseInt(const char* arg, const char* field, int minimum, int maximum) {
    std::istringstream input(arg);
    const auto value = ReadInt(input, field, minimum, maximum);
    std::string extra;
    if (input >> extra) throw std::invalid_argument(field);
    return value;
}

RenderConfig ReadConfig(int argc, char* argv[]) {
    RenderConfig config;
    constexpr int max_int = std::numeric_limits<int>::max();
    if (argc == 1) {
        std::cout << "Компоновщик прямоугольников. Вводите параметры по одному.\n\n";
        config.width = AskInt("Ширина изображения", 1, max_int);
        config.height = AskInt("Высота изображения", 1, max_int);
        config.r = AskColor("Фон: R");
        config.g = AskColor("Фон: G");
        config.b = AskColor("Фон: B");
        const int count = AskInt("Сколько прямоугольников", 0, max_int);
        for (int i = 0; i < count; ++i) config.rectangles.push_back(AskRect(i + 1));
        config.output = AskText("Имя выходного файла");
        if (config.output.empty()) config.output = "out.ppm";
        config.mode = AskMode();
        if (config.mode != Mode::Single) config.threads = AskInt("Количество потоков", 1, max_int);
        return config;
    }
    if (argc != 10 && argc != 12)
        throw std::invalid_argument("Использование: compositor W H R G B rectangles.txt out.ppm single|nolock|mutex threads [x y]");
    config.width = ParseInt(argv[1], "width", 1, max_int);
    config.height = ParseInt(argv[2], "height", 1, max_int);
    config.r = static_cast<unsigned char>(ParseInt(argv[3], "R", 0, 255));
    config.g = static_cast<unsigned char>(ParseInt(argv[4], "G", 0, 255));
    config.b = static_cast<unsigned char>(ParseInt(argv[5], "B", 0, 255));
    config.rectangles = LoadRectangles(argv[6]);
    config.output = argv[7];
    config.mode = ParseMode(argv[8]);
    config.threads = ParseInt(argv[9], "threads", 1, max_int);
    if (argc == 12) {
        config.query.emplace(ParseInt(argv[10], "x", 0, config.width - 1),
                             ParseInt(argv[11], "y", 0, config.height - 1));
    }
    return config;
}

#ifndef LAB2_COMPOSITOR_NO_MAIN
int main(int argc, char* argv[]) {
    setlocale(LC_ALL, "RU");
    try {
        const auto start = Clock::now();
        const auto start_text = NowText();
        const auto config = ReadConfig(argc, argv);
        Log("Начало работы: " + start_text);
        Log("Режим: " + ModeName(config.mode) + ", потоков: " +
            std::to_string(config.mode == Mode::Single ? 1 : config.threads));
        if (config.mode == Mode::NoLock)
            Log("Учебный режим nolock: перекрытия могут привести к гонке данных.");
        Canvas canvas(config.width, config.height, config.r, config.g, config.b);
        const auto paint_start = Clock::now();
        PaintAll(canvas, config.rectangles, config.mode, config.threads);
        Log("Рисование заняло, мс: " + std::to_string(MsSince(paint_start)));
        SavePpm(canvas, config.output);
        if (config.query) {
            const auto [x, y] = *config.query;
            const auto& pixel = PixelAt(canvas, x, y);
            std::cout << "Pixel (" << x << ',' << y << "): "
                      << static_cast<int>(pixel.r) << ' ' << static_cast<int>(pixel.g) << ' '
                      << static_cast<int>(pixel.b) << " priority=" << pixel.priority
                      << " owner=" << pixel.owner << '\n';
        }
        Log("Контрольная сумма: " + std::to_string(Checksum(canvas)));
        Log("Файл сохранён: " + config.output);
        Log("Конец работы: " + NowText());
        Log("Общее время работы, мс: " + std::to_string(MsSince(start)));
        return 0;
    } catch (const std::exception& error) {
        std::cerr << "Ошибка: " << error.what() << '\n';
        return 1;
    }
}
#endif
