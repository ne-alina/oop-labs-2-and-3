// Лабораторная № 2, вариант 4. Диспетчер выполнения программ.
#ifndef BOOST_ALL_NO_LIB
#define BOOST_ALL_NO_LIB
#endif
#ifndef BOOST_PROCESS_USE_STD_FS
#define BOOST_PROCESS_USE_STD_FS
#endif
#if defined(_WIN32) && !defined(_WIN32_WINNT)
#define _WIN32_WINNT 0x0A00
#endif
#include <boost/asio.hpp>    // асинхронный ввод-вывод и цикл событий (io_context)
#include <boost/asio/experimental/awaitable_operators.hpp>
#include <boost/process/v2/process.hpp>
#include <boost/process/v2/stdio.hpp>
#include <algorithm>
#include <filesystem>
#include <optional>
#include <limits>

#include <array>      // std::array — массив фиксированного размера
#include <chrono>     // работа со временем (секундомер, даты)
#include <ctime>      // std::time_t, std::localtime — перевод времени в календарный вид
#include <fstream>    // std::ifstream / std::ofstream — чтение и запись файлов
#include <random>
#include <string_view>
#include <iomanip>    // std::put_time — печать даты по шаблону
#include <iostream>   // std::cout, std::cerr — вывод на экран
#include <sstream>    // std::istringstream, std::ostringstream — строки, работающие как потоки
#include <stdexcept>  // std::runtime_error, std::invalid_argument — типы исключений
#include <string>     // std::string — строки
#include <system_error> // std::error_code — код ошибки системы
#include <thread>     // std::this_thread::sleep_for — пауза
#include <vector>     // std::vector — динамический массив

namespace asio = boost::asio;  // короткое имя (псевдоним) для Boost.Asio
namespace bp = boost::process::v2; // короткое имя (псевдоним) для Boost.Process

// «Секундомер»: не меняется, даже если пользователь переведёт системные часы.
namespace fs = std::filesystem;
fs::path Utf8Path(const std::string& value) {
    return fs::path(std::u8string(value.begin(), value.end()));
}
using Clock = std::chrono::steady_clock;

// ----------------------------------------------------------------------------
// 1. Данные: задача, результат, настройки
// ----------------------------------------------------------------------------

// Одна задача — что именно запустить.
struct Task {
    std::string program;             // путь к исполняемому файлу
    std::vector<std::string> args;   // аргументы командной строки
    std::string command_text;        // та же команда одной строкой (для отчёта)
};

// Результат одной задачи — всё, что потом попадёт в отчёт.
struct TaskResult {
    std::size_t id = 0;              // номер задачи, нумерация с 1
    std::string command_text;        // команда для отчёта
    bool launched = false;           // удалось ли запустить процесс
    std::string launch_error;        // текст ошибки запуска (если была)
    std::string io_error;            // ошибки чтения каналов или ожидания процесса
    std::string std_out;             // весь стандартный вывод
    std::string std_err;             // весь поток ошибок (хранится отдельно от stdout)
    int exit_code = -1;              // код завершения; -1 значит «неизвестно»

    // «wall» — настенные часы (календарное время), для записи в отчёт.
    std::chrono::system_clock::time_point wall_start;
    std::chrono::system_clock::time_point wall_finish;
    // «mono» — секундомер, для точного замера длительности.
    Clock::time_point mono_start;
    Clock::time_point mono_finish;
};

// Настройки, полученные из командной строки.
struct Config {
    std::string self_path;           // путь к этой программе (argv[0])
    std::string tasks_file;          // файл со списком задач
    std::size_t max_parallel = 1;    // сколько процессов может работать одновременно
    std::string report_path;         // куда записать отчёт
    bool async = true;               // true — асинхронный режим, false — синхронный
};

// ----------------------------------------------------------------------------
// 2. Вспомогательные функции: время, лог, строки
// ----------------------------------------------------------------------------

// Превращает момент времени в строку вида «2026-11-18 14:05:09».
std::string FormatTime(std::chrono::system_clock::time_point moment) {
    std::time_t seconds = std::chrono::system_clock::to_time_t(moment); // переводим в секунды с 1970 года
    std::ostringstream text;                                              // строка, в которую будем «печатать»
    std::tm local{};
#ifdef _WIN32
    localtime_s(&local, &seconds);
#else
    localtime_r(&seconds, &local);
#endif
    text << std::put_time(&local, "%Y-%m-%d %H:%M:%S"); // печатаем по шаблону даты
    return text.str();                                                    // достаём готовую строку
}

// Разница двух моментов в миллисекундах.
long long ElapsedMs(Clock::time_point from, Clock::time_point to) {
    return std::chrono::duration_cast<std::chrono::milliseconds>(to - from).count();
}

// Печатает сообщение в консоль, перед ним — текущее время.
void Log(const std::string& message) {
    std::cout << FormatTime(std::chrono::system_clock::now()) << " | " << message << '\n';
}

// Склеивает программу и аргументы в одну строку, например: "prog -a -b".
std::string JoinCommand(const std::string& program, const std::vector<std::string>& args) {
    std::string text = program;
    for (const std::string& arg : args) { // для каждого аргумента
        text += ' ';                      // добавляем пробел
        text += arg;                      // и сам аргумент
    }
    return text;
}

// Отмечает начало задачи: запоминает время и пишет в лог.
void MarkStarted(TaskResult& result) {
    result.wall_start = std::chrono::system_clock::now();
    result.mono_start = Clock::now();
    Log("Старт задачи #" + std::to_string(result.id) + ": " + result.command_text);
}

// Отмечает конец задачи: запоминает время и пишет итог в лог.
void MarkFinished(TaskResult& result) {
    result.wall_finish = std::chrono::system_clock::now();
    result.mono_finish = Clock::now();
    std::string status = result.launched
        ? "код " + std::to_string(result.exit_code)
        : "ошибка запуска: " + result.launch_error;
    Log("Задача #" + std::to_string(result.id) + " завершена, " + status +
        ", длительность " +
        std::to_string(ElapsedMs(result.mono_start, result.mono_finish)) + " мс");
}

// ----------------------------------------------------------------------------
// 3. Разбор командной строки и файла задач
// ----------------------------------------------------------------------------

// Разбирает argv: ./dispatcher <файл_задач> <max> <отчёт> <sync|async>
Config ParseCommandLine(int argc, char* argv[]) {
    if (argc != 5) {
        throw std::invalid_argument(
            "использование: dispatcher <файл_задач> <max_параллельно> <файл_отчёта> <sync|async>");
    }

    Config config;
    const auto executable = fs::absolute(Utf8Path(argv[0])).u8string();
    config.self_path.assign(executable.begin(), executable.end());
    config.tasks_file = argv[1];

    std::size_t used = 0;
    long long parallel = std::stoll(argv[2], &used); // превращаем текст в число (при ошибке — исключение)
    if (parallel < 1 || argv[2][used] != '\0' ||
        static_cast<unsigned long long>(parallel) > std::numeric_limits<std::size_t>::max()) {
        throw std::invalid_argument("max_параллельно должно быть не меньше 1");
    }
    config.max_parallel = static_cast<std::size_t>(parallel);
    config.report_path = argv[3];

    std::string mode = argv[4];
    if (mode == "async") {
        config.async = true;
    } else if (mode == "sync") {
        config.async = false;
    } else {
        throw std::invalid_argument("режим должен быть sync или async");
    }
    return config;
}

// Whitespace separates arguments outside double quotes. Backslashes are literal.
// Inside quotes a doubled quote denotes a literal quote, and "" denotes an empty argument.
std::vector<std::string> ParseTaskLine(const std::string& line) {
    std::vector<std::string> words;
    std::string token;
    bool quoted = false, started = false;
    for (std::size_t i = 0; i < line.size(); ++i) {
        const char c = line[i];
        if (c == '"') {
            if (quoted && i + 1 < line.size() && line[i + 1] == '"') {
                token += '"';
                ++i;
            } else {
                quoted = !quoted;
            }
            started = true;
        } else if (!quoted && (c == ' ' || c == '\t' || c == '\r')) {
            if (started) words.push_back(std::move(token));
            token.clear();
            started = false;
        } else {
            token += c;
            started = true;
        }
    }
    if (quoted) throw std::runtime_error("незакрытые кавычки");
    if (started) words.push_back(std::move(token));
    if (words.empty() || words.front().empty()) throw std::runtime_error("не указан файл программы");
    return words;
}

// Читает файл задач. Пустые строки и строки с # пропускаются.
std::vector<Task> ReadTasks(const std::string& path, const std::string& self_path) {
    std::ifstream file(Utf8Path(path));
    if (!file) {
        throw std::runtime_error("не удалось открыть файл задач: " + path);
    }

    std::vector<Task> tasks;
    std::string line;
    std::size_t line_number = 0;
    while (std::getline(file, line)) {
        ++line_number;            // читаем строку целиком
        if (line_number == 1 && line.starts_with("\xef\xbb\xbf")) line.erase(0, 3);
        const auto first = line.find_first_not_of(" \t\r");
        if (first == std::string::npos || line[first] == '#') continue;

        Task task;
        try {
            auto tokens = ParseTaskLine(line);
            task.program = tokens.front() == "@self" ? self_path : tokens.front();
            task.args.assign(tokens.begin() + 1, tokens.end());
            task.command_text = JoinCommand(task.program, task.args);
        } catch (const std::exception& e) {
            throw std::runtime_error(path + ":" + std::to_string(line_number) + ": " + e.what());
        }
        tasks.push_back(task);
    }
    if (file.bad()) throw std::runtime_error("Ошибка чтения: " + path);
    return tasks;
}

// ----------------------------------------------------------------------------
// 4. Вспомогательный режим: программа запускает сама себя как дочерний процесс
// ----------------------------------------------------------------------------

// Вызов: ./dispatcher --helper <код> <пауза_мс> <повторы> <текст_stdout> <текст_stderr>
int RunHelper(int argc, char* argv[]) {
    if (argc != 7) {
        std::cerr << "helper: нужно 5 аргументов после --helper\n";
        return 2;
    }

    int exit_code = std::stoi(argv[2]); // с каким кодом завершиться
    int pause_ms = std::stoi(argv[3]);  // сколько миллисекунд «работать»
    int repeat = std::stoi(argv[4]);    // сколько раз напечатать stdout (для большого объёма)

    for (int i = 0; i < repeat; ++i) {
        if (*argv[5]) std::cout << argv[5] << '\n';   // печатаем текст в стандартный вывод
    }
    if (*argv[6]) std::cerr << argv[6] << '\n';       // печатаем текст в поток ошибок

    std::cout.flush();                  // принудительно отправляем буферы
    std::cerr.flush();
    std::this_thread::sleep_for(std::chrono::milliseconds(pause_ms)); // имитация долгой работы
    return exit_code;                   // возвращаем код завершения
}

asio::awaitable<void> ReadPipeAsync(asio::readable_pipe& pipe, std::string& target, std::string& error) {
    std::array<char, 4096> buffer;
    for (;;) {
        boost::system::error_code ec;
        const auto count = co_await pipe.async_read_some(
            asio::buffer(buffer), asio::redirect_error(asio::use_awaitable, ec));
        target.append(buffer.data(), count);
        if (ec) {
            if (ec != asio::error::eof && ec != asio::error::broken_pipe) error = ec.message();
            co_return;
        }
    }
}

struct Channels {
    explicit Channels(const asio::any_io_executor& executor) : out(executor), err(executor) {}
    asio::readable_pipe out, err;
    std::string out_error, err_error;
};

#ifdef _WIN32
// Windows passes one command string. Quote each argument according to the C runtime rules.
std::wstring QuoteWindows(std::wstring_view argument) {
    std::wstring result(1, L'"');
    std::size_t slashes = 0;
    for (wchar_t c : argument) {
        if (c == L'\\') {
            ++slashes;
            continue;
        }
        result.append(c == L'"' ? 2 * slashes + 1 : slashes, L'\\');
        result += c;
        slashes = 0;
    }
    result.append(2 * slashes, L'\\');
    result += L'"';
    return result;
}
#endif

template<class Stdio>
std::optional<bp::process> Launch(const asio::any_io_executor& executor, const Task& task,
                                 Stdio make_stdio, TaskResult& result) {
    try {
        const auto executable = Utf8Path(task.program);
#ifdef _WIN32
        auto command = QuoteWindows(executable.native());
        for (const auto& arg : task.args) {
            command += L' ';
            command += QuoteWindows(Utf8Path(arg).native());
        }
        std::optional<bp::process> child(std::in_place, executor, executable, command.c_str(), make_stdio());
#else
        std::optional<bp::process> child(std::in_place, executor, executable, task.args, make_stdio());
#endif
        result.launched = true;
        return child;
    } catch (const std::exception& e) {
        result.launch_error = e.what();
        return std::nullopt;
    }
}

void RecordPipeErrors(const Channels& pipes, TaskResult& result) {
    if (!pipes.out_error.empty()) result.io_error += "stdout: " + pipes.out_error + " ";
    if (!pipes.err_error.empty()) result.io_error += "stderr: " + pipes.err_error;
}

class TemporaryOutputs {
    fs::path directory_;

public:
    TemporaryOutputs() {
        const auto parent = fs::temp_directory_path();
        std::random_device random;
        for (int attempt = 0; attempt < 16; ++attempt) {
            auto candidate = parent / ("lab2-dispatch-" + std::to_string(random()) + "-" + std::to_string(random()));
            if (fs::create_directory(candidate)) {
                directory_ = std::move(candidate);
                return;
            }
        }
        throw std::runtime_error("Не удалось создать временную папку для вывода");
    }
    TemporaryOutputs(const TemporaryOutputs&) = delete;
    TemporaryOutputs& operator=(const TemporaryOutputs&) = delete;
    fs::path out() const { return directory_ / "stdout"; }
    fs::path err() const { return directory_ / "stderr"; }
    ~TemporaryOutputs() {
        std::error_code ignored;
        fs::remove(out(), ignored);
        fs::remove(err(), ignored);
        fs::remove(directory_, ignored);
    }
};

std::string ReadOutput(const fs::path& path) {
    std::ifstream input(path, std::ios::binary);
    if (!input) throw std::runtime_error("Не удалось прочитать вывод процесса");
    std::ostringstream data;
    data << input.rdbuf();
    if (input.bad() || data.bad()) throw std::runtime_error("Ошибка чтения вывода процесса");
    return data.str();
}

void RunSync(const std::vector<Task>& tasks, std::vector<TaskResult>& results,
             std::vector<std::size_t>& completion_order) {
    asio::io_context io;
    for (std::size_t index = 0; index < tasks.size(); ++index) {
        auto& result = results[index];
        MarkStarted(result);
        // Files cannot fill up like pipes while the synchronous dispatcher is waiting.
        TemporaryOutputs files;
        auto process = Launch(io.get_executor(), tasks[index], [&] {
            return bp::process_stdio{nullptr, files.out(), files.err()};
        }, result);
        if (process) {
            boost::system::error_code ec;
            result.exit_code = process->wait(ec);
            if (ec) {
                result.exit_code = -1;
                result.io_error = "wait: " + ec.message() + " ";
            }
            try { result.std_out = ReadOutput(files.out()); }
            catch (const std::exception& e) { result.io_error += std::string("stdout: ") + e.what() + " "; }
            try { result.std_err = ReadOutput(files.err()); }
            catch (const std::exception& e) { result.io_error += std::string("stderr: ") + e.what(); }
        }
        completion_order.push_back(index);
        MarkFinished(result);
    }
}

asio::awaitable<void> WaitForExit(bp::process& process, TaskResult& result,
                                  std::size_t index, std::vector<std::size_t>& completion_order) {
    boost::system::error_code ec;
    result.exit_code = co_await process.async_wait(asio::redirect_error(asio::use_awaitable, ec));
    if (ec) {
        result.exit_code = -1;
        result.io_error = "wait: " + ec.message() + " ";
    }
    // The journal follows process notifications, even if a pipe still needs draining.
    completion_order.push_back(index);
}

asio::awaitable<void> RunWorker(const std::vector<Task>& tasks, std::vector<TaskResult>& results,
                                 std::vector<std::size_t>& completion_order, std::size_t& next) {
    const auto executor = co_await asio::this_coro::executor;
    while (next < tasks.size()) {
        const auto index = next++;
        auto& result = results[index];
        MarkStarted(result);
        Channels pipes(executor);
        auto process = Launch(executor, tasks[index], [&] {
            return bp::process_stdio{nullptr, pipes.out, pipes.err};
        }, result);
        if (process) {
            using namespace asio::experimental::awaitable_operators;
            co_await (ReadPipeAsync(pipes.out, result.std_out, pipes.out_error) &&
                      ReadPipeAsync(pipes.err, result.std_err, pipes.err_error) &&
                      WaitForExit(*process, result, index, completion_order));
            RecordPipeErrors(pipes, result);
        } else {
            completion_order.push_back(index);
        }
        MarkFinished(result);
    }
}

void RunAsync(const std::vector<Task>& tasks, std::size_t max_parallel, std::vector<TaskResult>& results,
              std::vector<std::size_t>& completion_order) {
    asio::io_context io;
    std::size_t next = 0;
    std::exception_ptr failure;
    for (std::size_t i = 0; i < std::min(max_parallel, tasks.size()); ++i) {
        asio::co_spawn(io, RunWorker(tasks, results, completion_order, next),
                       [&](std::exception_ptr error) { if (error && !failure) failure = error; });
    }
    io.run();
    if (failure) std::rethrow_exception(failure);
}

// ----------------------------------------------------------------------------
// 7. Отчёт
// ----------------------------------------------------------------------------

// Пишет в файл отчёта результаты всех задач и журнал завершений.
void WriteReport(const std::string& path,
                 const std::vector<TaskResult>& results,
                 const std::vector<std::size_t>& completion_order) {
    std::ofstream file(Utf8Path(path), std::ios::binary);
    if (!file) {
        throw std::runtime_error("не удалось создать файл отчёта: " + path);
    }

    file << "Отчёт диспетчера выполнения программ\n";
    file << "====================================\n\n";

    for (const TaskResult& r : results) {
        file << "Задача #" << r.id << "\n";
        file << "Команда: " << r.command_text << "\n";
        file << "Запуск: " << (r.launched ? "успешно" : "ошибка") << "\n";
        if (!r.launch_error.empty()) {
            file << "Ошибка запуска: " << r.launch_error << "\n";
        }
        file << "Начало: " << FormatTime(r.wall_start) << "\n";
        file << "Конец: " << FormatTime(r.wall_finish) << "\n";
        file << "Длительность, мс: " << ElapsedMs(r.mono_start, r.mono_finish) << "\n";
        file << "Код завершения: " << r.exit_code << "\n";
        if (!r.io_error.empty()) {
            file << "Ошибки каналов: " << r.io_error << "\n";
        }

        // stdout и stderr пишем отдельными блоками, как требует задание.
        file << "--- stdout ---\n" << r.std_out;
        if (!r.std_out.empty() && r.std_out.back() != '\n') {
            file << '\n';
        }
        file << "--- stderr ---\n" << r.std_err;
        if (!r.std_err.empty() && r.std_err.back() != '\n') {
            file << '\n';
        }
        file << '\n';
    }

    file << "Журнал завершений (в порядке уведомлений):\n";
    for (std::size_t index : completion_order) {
        file << "  задача #" << results[index].id << "\n";
    }
    file.close();
    if (!file) throw std::runtime_error("Не удалось записать отчёт: " + path);
}

// ----------------------------------------------------------------------------
// 8. main — точка входа
// ----------------------------------------------------------------------------

int DispatcherMain(int argc, char* argv[]) {
    try {
        // Если первый аргумент --helper, это дочерний процесс, а не диспетчер.
        if (argc > 1 && std::string(argv[1]) == "--helper") {
            return RunHelper(argc, argv);
        }

        Config config = ParseCommandLine(argc, argv);
        std::vector<Task> tasks = ReadTasks(config.tasks_file, config.self_path);

        const auto start_wall = std::chrono::system_clock::now(); // календарное время начала
        const auto start_mono = Clock::now();                     // секундомер старта
        Log("Время начала работы: " + FormatTime(start_wall));
        Log(std::string("Режим: ") + (config.async ? "async" : "sync") +
            ", задач: " + std::to_string(tasks.size()) +
            ", одновременно: " + std::to_string(config.max_parallel));

        std::vector<TaskResult> results(tasks.size());
        std::vector<std::size_t> completion_order;
        completion_order.reserve(tasks.size());
        for (std::size_t i = 0; i < tasks.size(); ++i) {
            results[i].id = i + 1;
            results[i].command_text = tasks[i].command_text;
        }
        if (config.async) RunAsync(tasks, config.max_parallel, results, completion_order);
        else RunSync(tasks, results, completion_order);

        WriteReport(config.report_path, results, completion_order);

        const auto finish_mono = Clock::now();
        Log("Время конца работы: " + FormatTime(std::chrono::system_clock::now()));
        Log("Общее время работы, мс: " + std::to_string(ElapsedMs(start_mono, finish_mono)));
        Log("Отчёт записан: " + config.report_path);
        return 0;
    } catch (const std::exception& error) {
        std::cerr << "Ошибка: " << error.what() << '\n';
        return 1;
    }
}

#ifdef _WIN32
int wmain(int argc, wchar_t* argv[]) {
    std::vector<std::string> arguments;
    arguments.reserve(argc);
    for (int i = 0; i < argc; ++i) {
        const auto value = fs::path(argv[i]).u8string();
        arguments.emplace_back(value.begin(), value.end());
    }
    std::vector<char*> pointers;
    for (auto& arg : arguments) pointers.push_back(arg.data());
    pointers.push_back(nullptr);
    return DispatcherMain(argc, pointers.data());
}
#else
int main(int argc, char* argv[]) { return DispatcherMain(argc, argv); }
#endif
