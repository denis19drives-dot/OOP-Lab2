#include <algorithm>
#include <array>
#include <chrono>
#include <cctype>
#include <cstdint>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iomanip>
#include <iostream>
#include <memory>
#include <mutex>
#include <numeric>
#include <sstream>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>
#ifdef _WIN32
#include <windows.h>
#endif
namespace fs = std::filesystem;
constexpr std::size_t kChannels = 3;
constexpr std::size_t kLevels = 256;
constexpr std::size_t kMaxPixels = 100'000'000;
constexpr std::size_t kMaxThreads = 256;
constexpr std::array<const char*, kChannels> kChannelNames = {"R", "G", "B"};
class Image {
public:
    Image(std::size_t width, std::size_t height, std::vector<std::uint8_t> samples)
    : width_(width), height_(height), samples_(std::move(samples)) {
        if (width_ == 0 || height_ == 0) {
            throw std::invalid_argument("Размер изображения должен быть положительным");
        }
        if (samples_.size() != width_ * height_ * kChannels) {
            throw std::invalid_argument("Количество байтов не соответствует размеру изображения");
        }
    }
    std::size_t width() const { return width_; }
    std::size_t height() const { return height_; }
    std::size_t pixelCount() const { return width_ * height_; }
    const std::vector<std::uint8_t>& samples() const { return samples_; }
    std::uint8_t sample(std::size_t pixel, std::size_t channel) const {
        return samples_[pixel * kChannels + channel];
    }
    void setSample(std::size_t pixel, std::size_t channel, std::uint8_t value) {
        samples_[pixel * kChannels + channel] = value;
    }
private:
    std::size_t width_;
    std::size_t height_;
    std::vector<std::uint8_t> samples_;
};
namespace ppm {
std::string readToken(std::istream& in) {
    std::string token;
    char c;
    while (in.get(c)) {
        if (c == '#') {
            in.ignore(std::numeric_limits<std::streamsize>::max(), '\n');
        } else if (std::isspace(static_cast<unsigned char>(c))) {
            if (!token.empty()) {
                break;
            }
        } else {
            token.push_back(c);
        }
    }
    return token;
}
std::size_t parseNumber(const std::string& token, const char* what) {
    if (token.empty()) {
        throw std::runtime_error(std::string("Некорректное поле PPM ") + what);
    }
    const bool digitsOnly = std::all_of(token.begin(), token.end(),
        [](unsigned char c) { return std::isdigit(c) != 0; });
    if (!digitsOnly) {
        throw std::runtime_error(std::string("Некорректное поле PPM ") + what);
    }
    try {
        return std::stoul(token);
    } catch (const std::out_of_range&) {
        throw std::runtime_error(std::string("Значение поля PPM ") + what + " слишком велико");
    }
}
Image read(std::istream& in) {
    if (readToken(in) != "P6") {
        throw std::runtime_error("Неподдерживаемый формат PPM");
    }
    const std::size_t width = parseNumber(readToken(in), "width");
    const std::size_t height = parseNumber(readToken(in), "height");
    const std::size_t maxValue = parseNumber(readToken(in), "max value");
    if (width == 0 || height == 0 || width > kMaxPixels / height) {
        throw std::runtime_error("Некорректный размер изображения PPM");
    }
    if (maxValue != 255) {
        throw std::runtime_error("Поддерживаются только 8-битные изображения PPM");
    }
    std::vector<std::uint8_t> samples(width * height * kChannels);
    in.read(reinterpret_cast<char*>(samples.data()), static_cast<std::streamsize>(samples.size()));
    if (static_cast<std::size_t>(in.gcount()) != samples.size()) {
        throw std::runtime_error("Данные пикселей PPM обрезаны");
    }
    return Image(width, height, std::move(samples));
}
void write(std::ostream& out, const Image& image) {
    out << "P6\n" << image.width() << ' ' << image.height() << "\n255\n";
    out.write(reinterpret_cast<const char*>(image.samples().data()),
              static_cast<std::streamsize>(image.samples().size()));
    if (!out) {
        throw std::runtime_error("Не удалось записать данные PPM");
    }
}
}
Image loadImage(const fs::path& path) {
    std::ifstream in(path, std::ios::binary);
    if (!in) {
        throw std::runtime_error("Не удалось открыть " + path.string());
    }
    try {
        return ppm::read(in);
    } catch (const std::exception& error) {
        throw std::runtime_error(path.string() + ": " + error.what());
    }
}
void saveImage(const fs::path& path, const Image& image) {
    std::ofstream out(path, std::ios::binary);
    if (!out) {
        throw std::runtime_error("Не удалось создать " + path.string());
    }
    ppm::write(out, image);
}
using ChannelCounts = std::array<std::uint64_t, kLevels>;
class Histograms {
public:
    virtual ~Histograms() = default;
    virtual void add(std::size_t channel, std::uint8_t value) = 0;
    const ChannelCounts& counts(std::size_t channel) const { return counts_[channel]; }
    std::uint64_t total(std::size_t channel) const {
        return std::accumulate(counts_[channel].begin(), counts_[channel].end(), std::uint64_t{0});
    }
protected:
    std::array<ChannelCounts, kChannels> counts_{};
};
class PlainHistograms : public Histograms {
public:
    void add(std::size_t channel, std::uint8_t value) override {
        ++counts_[channel][value];
    }
};
class LockedHistograms : public Histograms {
public:
    void add(std::size_t channel, std::uint8_t value) override {
        std::lock_guard<std::mutex> lock(mutexes_[channel]);
        ++counts_[channel][value];
    }
private:
    std::array<std::mutex, kChannels> mutexes_;
};
using HistogramsFactory = std::function<std::unique_ptr<Histograms>()>;
using RangeTask = std::function<void(std::size_t begin, std::size_t end)>;
class Executor {
public:
    virtual ~Executor() = default;
    virtual void forEachRange(std::size_t total, const RangeTask& task) const = 0;
};
class SequentialExecutor : public Executor {
public:
    void forEachRange(std::size_t total, const RangeTask& task) const override {
        task(0, total);
    }
};
class ThreadedExecutor : public Executor {
public:
    explicit ThreadedExecutor(std::size_t threads) : threads_(threads) {
        if (threads_ == 0) {
            throw std::invalid_argument("Число потоков должно быть положительным");
        }
    }
    void forEachRange(std::size_t total, const RangeTask& task) const override {
        const std::size_t workers = std::min(threads_, total);
        if (workers == 0) {
            return;
        }
        const std::size_t base = total / workers;
        const std::size_t extra = total % workers;
        std::vector<std::jthread> pool;
        pool.reserve(workers);
        std::size_t begin = 0;
        for (std::size_t i = 0; i < workers; ++i) {
            const std::size_t size = base + (i < extra ? 1 : 0);
            pool.emplace_back(task, begin, begin + size);
            begin += size;
        }
    }
private:
    std::size_t threads_;
};
using LookupTable = std::array<std::uint8_t, kLevels>;
LookupTable makeLookupTable(const ChannelCounts& counts, std::uint64_t pixelCount) {
    LookupTable table;
    std::iota(table.begin(), table.end(), std::uint8_t{0});
    ChannelCounts cdf;
    std::partial_sum(counts.begin(), counts.end(), cdf.begin());
    const auto firstNonZero = std::find_if(cdf.begin(), cdf.end(),
        [](std::uint64_t value) { return value > 0; });
    if (firstNonZero == cdf.end() || *firstNonZero >= pixelCount) {
        return table;
    }
    const std::uint64_t cdfMin = *firstNonZero;
    const std::uint64_t denominator = pixelCount - cdfMin;
    for (std::size_t level = 0; level < kLevels; ++level) {
        if (cdf[level] <= cdfMin) {
            table[level] = 0;
            continue;
        }
        const std::uint64_t numerator = 255 * (cdf[level] - cdfMin);
        table[level] = static_cast<std::uint8_t>((2 * numerator + denominator) / (2 * denominator));
    }
    return table;
}
class ContrastCorrector {
public:
    explicit ContrastCorrector(const Executor& executor) : executor_(executor) {}
    void countPixels(const Image& image, Histograms& histograms) const {
        executor_.forEachRange(image.pixelCount(), [&](std::size_t begin, std::size_t end) {
            for (std::size_t pixel = begin; pixel < end; ++pixel) {
                for (std::size_t channel = 0; channel < kChannels; ++channel) {
                    histograms.add(channel, image.sample(pixel, channel));
                }
            }
        });
    }
    void equalize(Image& image, const Histograms& histograms) const {
        std::array<LookupTable, kChannels> tables;
        for (std::size_t channel = 0; channel < kChannels; ++channel) {
            tables[channel] = makeLookupTable(histograms.counts(channel), image.pixelCount());
        }
        executor_.forEachRange(image.pixelCount(), [&](std::size_t begin, std::size_t end) {
            for (std::size_t pixel = begin; pixel < end; ++pixel) {
                for (std::size_t channel = 0; channel < kChannels; ++channel) {
                    image.setSample(pixel, channel, tables[channel][image.sample(pixel, channel)]);
                }
            }
        });
    }
private:
    const Executor& executor_;
};
class Logger {
public:
    explicit Logger(std::ostream& out) : out_(out) {}
    void log(const std::string& message) { out_ << message << '\n'; }
private:
    std::ostream& out_;
};
class Stopwatch {
    using Clock = std::chrono::steady_clock;
public:
    double elapsedMs() const {
        return std::chrono::duration<double, std::milli>(Clock::now() - start_).count();
    }
private:
    Clock::time_point start_ = Clock::now();
};
std::string formatMs(double milliseconds) {
    std::ostringstream out;
    out << std::fixed << std::setprecision(3) << milliseconds << " ms";
    return out.str();
}
std::string currentTimestamp() {
    const auto now = std::chrono::system_clock::now();
    const std::time_t time = std::chrono::system_clock::to_time_t(now);
    const auto millis = std::chrono::duration_cast<std::chrono::milliseconds>(now.time_since_epoch()).count() % 1000;
    std::ostringstream out;
    out << std::put_time(std::localtime(&time), "%Y-%m-%d %H:%M:%S")
        << '.' << std::setfill('0') << std::setw(3) << millis;
    return out.str();
}
class ImageProcessor {
public:
    ImageProcessor(const Executor& executor, HistogramsFactory factory, Logger& logger)
    : corrector_(executor), factory_(std::move(factory)), logger_(logger) {}
    void process(const fs::path& input, const fs::path& output) const {
        Stopwatch watch;
        Image image = loadImage(input);
        const std::unique_ptr<Histograms> histograms = factory_();
        corrector_.countPixels(image, *histograms);
        logChannels(*histograms, image.pixelCount());
        corrector_.equalize(image, *histograms);
        saveImage(output, image);
        logger_.log(input.string() + " -> " + output.string() + " (" + std::to_string(image.width()) + "x"
            + std::to_string(image.height()) + "), " + formatMs(watch.elapsedMs()));
    }
private:
    void logChannels(const Histograms& histograms, std::size_t pixelCount) const {
        for (std::size_t channel = 0; channel < kChannels; ++channel) {
            const std::uint64_t counted = histograms.total(channel);
            logger_.log(std::string("  channel ") + kChannelNames[channel] + ": counted " + std::to_string(counted)
                + " of " + std::to_string(pixelCount) + ", lost " + std::to_string(pixelCount - counted));
        }
    }
    ContrastCorrector corrector_;
    HistogramsFactory factory_;
    Logger& logger_;
};
enum class Mode { Sequential, Unsynchronized, Synchronized };
struct Options {
    Mode mode = Mode::Sequential;
    std::size_t threads = std::max(1u, std::thread::hardware_concurrency());
    std::vector<fs::path> inputs;
    fs::path output;
};
std::string toString(Mode mode) {
    switch (mode) {
        case Mode::Sequential: return "seq";
        case Mode::Unsynchronized: return "unsafe";
        case Mode::Synchronized: return "sync";
    }
    throw std::logic_error("Неизвестный режим");
}
Mode parseMode(const std::string& text) {
    for (Mode mode : {Mode::Sequential, Mode::Unsynchronized, Mode::Synchronized}) {
        if (toString(mode) == text) {
            return mode;
        }
    }
    throw std::invalid_argument("Неизвестный режим: " + text);
}
std::size_t parseThreads(const std::string& text) {
    const bool digitsOnly = !text.empty() && text.size() <= 4
        && std::all_of(text.begin(), text.end(), [](unsigned char c) { return std::isdigit(c) != 0; });
    const std::size_t value = digitsOnly ? std::stoul(text) : 0;
    if (value < 1 || value > kMaxThreads) {
        throw std::invalid_argument("Число потоков должно быть от 1 до " + std::to_string(kMaxThreads));
    }
    return value;
}
const std::string& nextValue(const std::vector<std::string>& args, std::size_t& index) {
    if (index + 1 >= args.size()) {
        throw std::invalid_argument("Не указано значение для " + args[index]);
    }
    return args[++index];
}
Options parseOptions(const std::vector<std::string>& args) {
    Options options;
    for (std::size_t i = 0; i < args.size(); ++i) {
        const std::string& arg = args[i];
        if (arg == "--mode") {
            options.mode = parseMode(nextValue(args, i));
        } else if (arg == "--threads") {
            options.threads = parseThreads(nextValue(args, i));
        } else if (arg == "--output") {
            options.output = nextValue(args, i);
        } else if (arg.rfind("--", 0) == 0) {
            throw std::invalid_argument("Неизвестный параметр: " + arg);
        } else {
            options.inputs.push_back(arg);
        }
    }
    if (options.inputs.empty()) {
        throw std::invalid_argument("Нужно указать хотя бы одно входное изображение");
    }
    if (options.output.empty()) {
        throw std::invalid_argument("Нужно указать путь вывода(--output)");
    }
    return options;
}
struct Strategy {
    std::unique_ptr<Executor> executor;
    HistogramsFactory histograms;
};
Strategy makeStrategy(const Options& options) {
    const HistogramsFactory plain = [] { return std::make_unique<PlainHistograms>(); };
    const HistogramsFactory locked = [] { return std::make_unique<LockedHistograms>(); };
    switch (options.mode) {
        case Mode::Sequential:
            return {std::make_unique<SequentialExecutor>(), plain};
        case Mode::Unsynchronized:
            return {std::make_unique<ThreadedExecutor>(options.threads), plain};
        case Mode::Synchronized:
            return {std::make_unique<ThreadedExecutor>(options.threads), locked};
    }
    throw std::logic_error("Неизвестный режим");
}
fs::path resolveOutputPath(const fs::path& input, const fs::path& output, bool severalInputs) {
    if (severalInputs || fs::is_directory(output)) {
        fs::create_directories(output);
        return output / input.filename();
    }
    if (output.has_parent_path()) {
        fs::create_directories(output.parent_path());
    }
    return output;
}
#ifndef LAB_TESTS
int main(int argc, char** argv) {
    #ifdef _WIN32
    SetConsoleOutputCP(65001);
    SetConsoleCP(65001);
    #endif
    try {
        const Options options = parseOptions(std::vector<std::string>(argv + 1, argv + argc));
        const Strategy strategy = makeStrategy(options);
        Logger logger(std::cout);
        const ImageProcessor processor(*strategy.executor, strategy.histograms, logger);
        const bool severalInputs = options.inputs.size() > 1;
        logger.log("Режим: " + toString(options.mode) + (options.mode == Mode::Sequential
            ? std::string() : ", потоков: " + std::to_string(options.threads)));
        logger.log("Начало: " + currentTimestamp());
        Stopwatch watch;
        for (const fs::path& input : options.inputs) {
            processor.process(input, resolveOutputPath(input, options.output, severalInputs));
        }
        const double elapsed = watch.elapsedMs();
        logger.log("Конец: " + currentTimestamp());
        logger.log("Время работы: " + formatMs(elapsed));
        return 0;
    } catch (const std::invalid_argument& error) {
        std::cerr << "Ошибка: " << error.what() << "\n"
            << "Использование: contrast [--mode seq|unsafe|sync] [--threads N] --output PATH image.ppm [image2.ppm ...]\n";
        return 2;
    } catch (const std::exception& error) {
        std::cerr << "Ошибка: " << error.what() << '\n';
        return 1;
    }
}
#else
#include <atomic>
#include <random>
namespace {
int failures = 0;
void check(bool condition, const char* expression, int line) {
    if (!condition) {
        ++failures;
        std::cerr << "  FAILED line " << line << ": " << expression << '\n';
    }
}
#define CHECK(expression) check((expression), #expression, __LINE__)
template <class Exception = std::exception, class Action>
bool throwsError(Action&& action) {
    try {
        action();
    } catch (const Exception&) {
        return true;
    } catch (...) {
    }
    return false;
}
Image imageFromBytes(std::size_t width, std::size_t height, const std::string& bytes) {
    return Image(width, height, std::vector<std::uint8_t>(bytes.begin(), bytes.end()));
}
Image parsePpm(const std::string& text) {
    std::istringstream in(text);
    return ppm::read(in);
}
Image randomImage(std::size_t width, std::size_t height, unsigned seed) {
    std::mt19937 generator(seed);
    std::vector<std::uint8_t> samples(width * height * kChannels);
    for (std::uint8_t& value : samples) {
        value = static_cast<std::uint8_t>(generator() % 200 + 20);
    }
    return Image(width, height, std::move(samples));
}
void lookupMatchesHandCalculation() {
    ChannelCounts counts{};
    counts[10] = 1;
    counts[20] = 2;
    counts[30] = 1;
    const LookupTable table = makeLookupTable(counts, 4);
    CHECK(table[10] == 0);
    CHECK(table[20] == 170);
    CHECK(table[30] == 255);
    CHECK(table[5] == 0);
}
void lookupRoundsHalfUp() {
    ChannelCounts counts{};
    counts[10] = 1;
    counts[20] = 1;
    counts[30] = 1;
    const LookupTable table = makeLookupTable(counts, 3);
    CHECK(table[20] == 128);
    CHECK(table[30] == 255);
}
void lookupKeepsConstantChannel() {
    ChannelCounts counts{};
    counts[77] = 5;
    const LookupTable table = makeLookupTable(counts, 5);
    for (std::size_t level = 0; level < kLevels; ++level) {
        CHECK(table[level] == level);
    }
}
void lockedHistogramIsExactUnderThreads() {
    LockedHistograms histograms;
    const ThreadedExecutor executor(4);
    executor.forEachRange(200000, [&](std::size_t begin, std::size_t end) {
        for (std::size_t i = begin; i < end; ++i) {
            histograms.add(1, 7);
        }
    });
    CHECK(histograms.counts(1)[7] == 200000);
    CHECK(histograms.total(0) == 0);
    CHECK(histograms.total(2) == 0);
}
void threadedExecutorCoversEveryIndexOnce() {
    for (std::size_t total : {0u, 1u, 5u, 100u}) {
        for (std::size_t threads : {1u, 3u, 8u}) {
            std::vector<std::uint8_t> marks(total, 0);
            std::atomic<std::size_t> calls{0};
            ThreadedExecutor(threads).forEachRange(total, [&](std::size_t begin, std::size_t end) {
                ++calls;
                for (std::size_t i = begin; i < end; ++i) {
                    ++marks[i];
                }
            });
            CHECK(std::all_of(marks.begin(), marks.end(), [](std::uint8_t mark) { return mark == 1; }));
            CHECK(calls == std::min(total, threads));
        }
    }
}
void ppmRejectsInvalidInput() {
    const std::string pixels = "abc";
    CHECK(throwsError<std::runtime_error>([&] { parsePpm(""); }));
    CHECK(throwsError<std::runtime_error>([&] { parsePpm("P3\n1 1\n255\n" + pixels); }));
    CHECK(throwsError<std::runtime_error>([&] { parsePpm("P6\n0 1\n255\n" + pixels); }));
    CHECK(throwsError<std::runtime_error>([&] { parsePpm("P6\n1 x\n255\n" + pixels); }));
    CHECK(throwsError<std::runtime_error>([&] { parsePpm("P6\n1 1\n65535\n" + pixels); }));
    CHECK(throwsError<std::runtime_error>([&] { parsePpm("P6\n2 1\n255\nabc"); }));
}
void correctorKeepsSinglePixel() {
    Image image = imageFromBytes(1, 1, "\x0a\x14\x1e");
    const SequentialExecutor executor;
    const ContrastCorrector corrector(executor);
    PlainHistograms histograms;
    corrector.countPixels(image, histograms);
    corrector.equalize(image, histograms);
    CHECK(image.sample(0, 0) == 10);
    CHECK(image.sample(0, 1) == 20);
    CHECK(image.sample(0, 2) == 30);
}
void synchronizedThreadsMatchSequentialResult() {
    Image sequential = randomImage(37, 23, 42);
    Image threaded = sequential;
    const SequentialExecutor sequentialExecutor;
    PlainHistograms plain;
    const ContrastCorrector sequentialCorrector(sequentialExecutor);
    sequentialCorrector.countPixels(sequential, plain);
    sequentialCorrector.equalize(sequential, plain);
    const ThreadedExecutor threadedExecutor(5);
    LockedHistograms locked;
    const ContrastCorrector threadedCorrector(threadedExecutor);
    threadedCorrector.countPixels(threaded, locked);
    threadedCorrector.equalize(threaded, locked);
    for (std::size_t channel = 0; channel < kChannels; ++channel) {
        CHECK(plain.counts(channel) == locked.counts(channel));
        CHECK(locked.total(channel) == threaded.pixelCount());
    }
    CHECK(sequential.samples() == threaded.samples());
}
void optionsAcceptValidArguments() {
    const Options options = parseOptions({"--mode", "sync", "--threads", "4", "--output", "out", "a.ppm", "b.ppm"});
    CHECK(options.mode == Mode::Synchronized);
    CHECK(options.threads == 4);
    CHECK(options.output == "out");
    CHECK(options.inputs.size() == 2);
    CHECK(parseOptions({"--output", "o.ppm", "a.ppm"}).mode == Mode::Sequential);
}
struct TestCase {
    const char* name;
    void (*run)();
};
}
int main() {
    #ifdef _WIN32
    SetConsoleOutputCP(65001);
    SetConsoleCP(65001);
    #endif
    const std::vector<TestCase> tests = {
        {"lookupMatchesHandCalculation", lookupMatchesHandCalculation},
        {"lookupRoundsHalfUp", lookupRoundsHalfUp},
        {"lookupKeepsConstantChannel", lookupKeepsConstantChannel},
        {"lockedHistogramIsExactUnderThreads", lockedHistogramIsExactUnderThreads},
        {"threadedExecutorCoversEveryIndexOnce", threadedExecutorCoversEveryIndexOnce},
        {"ppmRejectsInvalidInput", ppmRejectsInvalidInput},
        {"correctorKeepsSinglePixel", correctorKeepsSinglePixel},
        {"synchronizedThreadsMatchSequentialResult", synchronizedThreadsMatchSequentialResult},
        {"optionsAcceptValidArguments", optionsAcceptValidArguments},
    };
    for (const TestCase& test : tests) {
        const int before = failures;
        test.run();
        std::cout << (failures == before ? "[ OK ] " : "[FAIL] ") << test.name << '\n';
    }
    std::cout << (failures == 0 ? "Все тесты пройдены" : "Несколько тестов провалено") << std::endl;
    return failures == 0 ? 0 : 1;
}
#endif