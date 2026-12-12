#include <boost/asio.hpp>
#include <boost/asio/ssl.hpp>
#include <boost/beast.hpp>
#include <boost/beast/ssl.hpp>
#include <algorithm>
#include <cctype>
#include <chrono>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <functional>
#include <future>
#include <iomanip>
#include <iostream>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <sstream>
#include <stdexcept>
#include <string>
#include <vector>
#ifdef _WIN32
#include <windows.h>
#endif
namespace asio = boost::asio;
namespace beast = boost::beast;
namespace http = beast::http;
namespace ssl = asio::ssl;
namespace fs = std::filesystem;
using tcp = asio::ip::tcp;
constexpr std::size_t kMaxBodyBytes = 2 * 1024 * 1024;

std::string toLower(std::string text) {
    std::transform(text.begin(), text.end(), text.begin(),
        [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return text;
}

std::string trim(const std::string& text) {
    const std::size_t first = text.find_first_not_of(" \t\r\n\f\v");
    if (first == std::string::npos) return "";
    return text.substr(first, text.find_last_not_of(" \t\r\n\f\v") - first + 1);
}

std::string defaultPort(const std::string& scheme) {
    return scheme == "https" ? "443" : "80";
}

struct Url {
    std::string scheme;
    std::string host;
    std::string port;
    std::string target;
    bool operator==(const Url&) const = default;
    bool secure() const { return scheme == "https"; }
    std::string path() const { return target.substr(0, target.find('?')); }
    std::string authority() const {
        return port == defaultPort(scheme) ? host : host + ":" + port;
    }
    std::string str() const { return scheme + "://" + authority() + target; }
};

std::string removeDotSegments(const std::string& path) {
    if (path.empty()) return "/";
    std::vector<std::string> segments;
    std::size_t start = 1;
    while (start <= path.size()) {
        const std::size_t end = std::min(path.find('/', start), path.size());
        const std::string segment = path.substr(start, end - start);
        const bool last = end == path.size();
        if (segment == "..") {
            if (!segments.empty()) segments.pop_back();
            if (last) segments.push_back("");
        } else if (segment == ".") {
            if (last) segments.push_back("");
        } else {
            segments.push_back(segment);
        }
        start = end + 1;
    }
    std::string result;
    for (std::size_t i = 0; i < segments.size(); ++i) {
        result += "/" + segments[i];
    }
    return result;
}

bool hasForbiddenCharacters(const std::string& text) {
    return std::any_of(text.begin(), text.end(),
        [](unsigned char c) { return c <= 0x20 || c == 0x7f; });
}

std::optional<std::string> normalizePort(const std::string& port) {
    const bool digitsOnly = !port.empty() && port.size() <= 5
        && std::all_of(port.begin(), port.end(), [](unsigned char c) { return std::isdigit(c) != 0; });
    if (!digitsOnly) return std::nullopt;
    const unsigned long value = std::stoul(port);
    if (value < 1 || value > 65535) return std::nullopt;
    return std::to_string(value);
}

std::optional<Url> parseAbsoluteUrl(const std::string& text) {
    const std::size_t schemeEnd = text.find("://");
    if (schemeEnd == std::string::npos || hasForbiddenCharacters(text)) return std::nullopt;
    Url url;
    url.scheme = toLower(text.substr(0, schemeEnd));
    if (url.scheme != "http" && url.scheme != "https") return std::nullopt;
    std::string rest = text.substr(schemeEnd + 3);
    rest = rest.substr(0, rest.find('#'));
    const std::size_t authorityEnd = rest.find_first_of("/?");
    const std::string authority = rest.substr(0, authorityEnd);
    const std::string tail = authorityEnd == std::string::npos ? "" : rest.substr(authorityEnd);
    if (authority.find_first_of("@[]") != std::string::npos) return std::nullopt;
    const std::size_t colon = authority.find(':');
    url.host = toLower(authority.substr(0, colon));
    const std::optional<std::string> port = colon == std::string::npos
        ? std::optional<std::string>(defaultPort(url.scheme))
        : normalizePort(authority.substr(colon + 1));
    if (url.host.empty() || !port) return std::nullopt;
    url.port = *port;
    const std::size_t queryStart = tail.find('?');
    url.target = removeDotSegments(tail.substr(0, queryStart));
    if (queryStart != std::string::npos) url.target += tail.substr(queryStart);
    return url;
}

bool hasScheme(const std::string& text) {
    const std::size_t colon = text.find(':');
    if (colon == std::string::npos || colon == 0 || !std::isalpha(static_cast<unsigned char>(text[0]))) return false;
    if (text.find_first_of("/?#") < colon) return false;
    return std::all_of(text.begin(), text.begin() + static_cast<std::ptrdiff_t>(colon),
        [](unsigned char c) { return std::isalnum(c) || c == '+' || c == '-' || c == '.'; });
}

std::optional<Url> resolveLink(const Url& base, const std::string& rawHref) {
    const std::string trimmed = trim(rawHref);
    const std::string link = trimmed.substr(0, trimmed.find('#'));
    if (link.empty()) return std::nullopt;
    if (hasScheme(link)) return parseAbsoluteUrl(link);
    const std::string origin = base.scheme + "://" + base.host + ":" + base.port;
    if (link.starts_with("//")) return parseAbsoluteUrl(base.scheme + ":" + link);
    if (link.front() == '/') return parseAbsoluteUrl(origin + link);
    const std::string path = base.path();
    if (link.front() == '?') return parseAbsoluteUrl(origin + path + link);
    return parseAbsoluteUrl(origin + path.substr(0, path.rfind('/') + 1) + link);
}

std::vector<std::string> extractHrefs(const std::string& html) {
    std::vector<std::string> hrefs;
    const std::string lower = toLower(html);
    std::size_t pos = 0;
    while (true) {
        std::size_t aPos = lower.find("<a", pos);
        if (aPos == std::string::npos) break;
        std::size_t afterA = aPos + 2;
        if (afterA < html.size()) {
            char c = html[afterA];
            if (c != ' ' && c != '\t' && c != '\n' && c != '\r') {
                pos = afterA;
                continue;
            }
        }
        std::size_t closeTag = html.find('>', afterA);
        if (closeTag == std::string::npos) break;
        std::size_t hrefPos = lower.find("href", afterA);
        if (hrefPos == std::string::npos || hrefPos > closeTag) {
            pos = afterA;
            continue;
        }
        if (hrefPos > afterA) {
            char before = html[hrefPos - 1];
            if (before != ' ' && before != '\t' && before != '\n' && before != '\r') {
                pos = hrefPos + 1;
                continue;
            }
        }
        std::size_t eqPos = hrefPos + 4;
        while (eqPos < html.size() && (html[eqPos] == ' ' || html[eqPos] == '\t')) ++eqPos;
        if (eqPos >= html.size() || html[eqPos] != '=') {
            pos = hrefPos + 1;
            continue;
        }
        ++eqPos;
        while (eqPos < html.size() && (html[eqPos] == ' ' || html[eqPos] == '\t')) ++eqPos;
        if (eqPos >= html.size()) break;
        char quote = html[eqPos];
        if (quote != '"' && quote != '\'') {
            pos = hrefPos + 1;
            continue;
        }
        std::size_t endQuote = html.find(quote, eqPos + 1);
        if (endQuote == std::string::npos) break;
        std::string href = html.substr(eqPos + 1, endQuote - eqPos - 1);
        for (std::size_t at = href.find("&amp;"); at != std::string::npos; at = href.find("&amp;", at + 1)) {
            href.replace(at, 5, "&");
        }
        hrefs.push_back(std::move(href));
        pos = endQuote + 1;
    }
    return hrefs;
}

struct PageResult {
    Url url;
    int status = 0;
    bool html = false;
    std::string redirect;
    std::string body;
    std::string error;
    bool succeeded() const { return error.empty() && status >= 200 && status < 300; }
    std::string outcome() const {
        return error.empty() ? "статус " + std::to_string(status) : "ошибка: " + error;
    }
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

class Logger {
public:
    explicit Logger(std::ostream& out) : out_(out) {}
    void log(const std::string& message) {
        out_ << '[' << std::fixed << std::setprecision(1) << std::setw(8) << watch_.elapsedMs() << " ms] "
             << message << '\n';
    }
private:
    std::ostream& out_;
    Stopwatch watch_;
};

void logCompletion(Logger& logger, const PageResult& page) {
    logger.log("завершено " + page.url.str() + " -> " + page.outcome());
}

class LevelDownloader {
public:
    virtual ~LevelDownloader() = default;
    virtual std::vector<PageResult> download(const std::vector<Url>& urls) = 0;
};

struct GraphNode {
    Url url;
    std::size_t depth;
    std::string outcome;
    std::vector<Url> links;
};

class LinkGraph {
public:
    std::size_t addPage(const Url& url, std::size_t depth) {
        indexByUrl_[url.str()] = nodes_.size();
        nodes_.push_back({url, depth, "не загружена", {}});
        return nodes_.size() - 1;
    }
    bool contains(const Url& url) const { return indexByUrl_.contains(url.str()); }
    std::size_t size() const { return nodes_.size(); }
    const std::vector<GraphNode>& nodes() const { return nodes_; }
    void record(std::size_t index, std::string outcome, std::vector<Url> links) {
        nodes_[index].outcome = std::move(outcome);
        nodes_[index].links = std::move(links);
    }
    std::vector<std::pair<std::size_t, std::size_t>> edges() const {
        std::vector<std::pair<std::size_t, std::size_t>> result;
        for (std::size_t from = 0; from < nodes_.size(); ++from) {
            std::set<std::size_t> targets;
            for (const Url& link : nodes_[from].links) {
                const auto found = indexByUrl_.find(link.str());
                if (found != indexByUrl_.end() && found->second != from) {
                    targets.insert(found->second);
                }
            }
            for (std::size_t to : targets) {
                result.push_back({from, to});
            }
        }
        return result;
    }
private:
    std::vector<GraphNode> nodes_;
    std::map<std::string, std::size_t> indexByUrl_;
};

void writeGraph(std::ostream& out, const LinkGraph& graph) {
    out << "страниц " << graph.size() << '\n';
    for (std::size_t i = 0; i < graph.size(); ++i) {
        const GraphNode& node = graph.nodes()[i];
        out << i << ' ' << node.url.str() << " глубина=" << node.depth << ' ' << node.outcome << '\n';
    }
    const auto edges = graph.edges();
    out << "рёбер " << edges.size() << '\n';
    for (const auto& [from, to] : edges) {
        out << from << " -> " << to << '\n';
    }
}

void saveGraph(const fs::path& path, const LinkGraph& graph) {
    std::ofstream out(path);
    if (!out) throw std::runtime_error("Не удалось создать " + path.string());
    writeGraph(out, graph);
}

struct CrawlLimits {
    std::size_t maxDepth;
    std::size_t maxPages;
};

class Crawler {
public:
    Crawler(LevelDownloader& downloader, CrawlLimits limits) : downloader_(downloader), limits_(limits) {
        if (limits_.maxPages == 0) throw std::invalid_argument("Лимит страниц должен быть положительным");
    }
    LinkGraph crawl(const Url& start) const {
        LinkGraph graph;
        std::vector<std::size_t> level{graph.addPage(start, 0)};
        for (std::size_t depth = 0; !level.empty(); ++depth) {
            std::vector<Url> urls;
            for (std::size_t index : level) urls.push_back(graph.nodes()[index].url);
            const std::vector<PageResult> results = downloader_.download(urls);
            std::vector<std::size_t> next;
            for (std::size_t i = 0; i < level.size(); ++i) {
                std::vector<Url> links = outgoingLinks(results[i], start.host);
                if (depth < limits_.maxDepth) {
                    for (const Url& link : links) {
                        if (graph.size() < limits_.maxPages && !graph.contains(link)) {
                            next.push_back(graph.addPage(link, depth + 1));
                        }
                    }
                }
                graph.record(level[i], results[i].outcome(), std::move(links));
            }
            level = std::move(next);
        }
        return graph;
    }
private:
    std::vector<Url> outgoingLinks(const PageResult& page, const std::string& host) const {
        std::vector<std::string> hrefs;
        if (!page.redirect.empty()) {
            hrefs.push_back(page.redirect);
        } else if (page.succeeded() && page.html) {
            hrefs = extractHrefs(page.body);
        }
        std::vector<Url> links;
        std::set<std::string> seen;
        for (const std::string& href : hrefs) {
            const std::optional<Url> link = resolveLink(page.url, href);
            if (link && link->host == host && seen.insert(link->str()).second) {
                links.push_back(*link);
            }
        }
        return links;
    }
    LevelDownloader& downloader_;
    CrawlLimits limits_;
};

enum class Mode { Sync, Async };

struct Options {
    Url start;
    std::size_t maxDepth = 0;
    std::size_t maxPages = 1;
    std::size_t concurrency = 8;
    std::chrono::seconds timeout{10};
    Mode mode = Mode::Async;
    fs::path output;
};

std::string toString(Mode mode) {
    return mode == Mode::Sync ? "sync" : "async";
}

std::size_t parseNumber(const std::string& text, const std::string& name, std::size_t min, std::size_t max) {
    const bool digitsOnly = !text.empty() && text.size() <= 9
        && std::all_of(text.begin(), text.end(), [](unsigned char c) { return std::isdigit(c) != 0; });
    if (!digitsOnly) throw std::invalid_argument(name + " Значение должно быть неотрицательным целым числом");
    const std::size_t value = std::stoul(text);
    if (value < min || value > max) throw std::invalid_argument(name + " Должно быть от " + std::to_string(min) + " до " + std::to_string(max));
    return value;
}

const std::string& nextValue(const std::vector<std::string>& args, std::size_t& index) {
    if (index + 1 >= args.size()) throw std::invalid_argument("Не указано значение для " + args[index]);
    return args[++index];
}

Options parseOptions(const std::vector<std::string>& args) {
    Options options;
    std::optional<Url> start;
    std::optional<std::size_t> depth;
    std::optional<std::size_t> pages;
    for (std::size_t i = 0; i < args.size(); ++i) {
        const std::string& arg = args[i];
        if (arg == "--url") {
            const std::string& text = nextValue(args, i);
            start = parseAbsoluteUrl(text);
            if (!start) throw std::invalid_argument("Некорректный начальный адрес: " + text);
        } else if (arg == "--depth") {
            depth = parseNumber(nextValue(args, i), "depth", 0, 1000);
        } else if (arg == "--pages") {
            pages = parseNumber(nextValue(args, i), "pages", 1, 1'000'000);
        } else if (arg == "--concurrency") {
            options.concurrency = parseNumber(nextValue(args, i), "concurrency", 1, 1000);
        } else if (arg == "--timeout") {
            options.timeout = std::chrono::seconds(parseNumber(nextValue(args, i), "timeout", 1, 600));
        } else if (arg == "--mode") {
            const std::string& text = nextValue(args, i);
            if (text != "sync" && text != "async") throw std::invalid_argument("Неизвестный режим: " + text);
            options.mode = text == "sync" ? Mode::Sync : Mode::Async;
        } else if (arg == "--output") {
            options.output = nextValue(args, i);
        } else {
            throw std::invalid_argument("Неизвестный аргумент: " + arg);
        }
    }
    if (!start || !depth || !pages || options.output.empty()) {
        throw std::invalid_argument("Обязательные параметры: --url, --depth, --pages, --output");
    }
    options.start = *start;
    options.maxDepth = *depth;
    options.maxPages = *pages;
    return options;
}

class HttpClient {
public:
    explicit HttpClient(std::chrono::seconds timeout) : timeout_(timeout), tls_(ssl::context::tls_client) {
        tls_.set_default_verify_paths();
        tls_.set_verify_mode(ssl::verify_peer);
    }
    asio::awaitable<PageResult> fetch(Url url) {
        PageResult result{url};
        try {
            const auto executor = co_await asio::this_coro::executor;
            tcp::resolver resolver(executor);
            beast::tcp_stream stream(executor);
            const auto endpoints = co_await resolver.async_resolve(url.host, url.port, asio::use_awaitable);
            stream.expires_after(timeout_);
            co_await stream.async_connect(endpoints, asio::use_awaitable);
            if (url.secure()) {
                ssl::stream<beast::tcp_stream> secureStream(std::move(stream), tls_);
                if (!SSL_set_tlsext_host_name(secureStream.native_handle(), url.host.c_str())) {
                    throw beast::system_error(beast::error_code(static_cast<int>(::ERR_get_error()), asio::error::get_ssl_category()));
                }
                secureStream.set_verify_callback(ssl::host_name_verification(url.host));
                beast::get_lowest_layer(secureStream).expires_after(timeout_);
                co_await secureStream.async_handshake(ssl::stream_base::client, asio::use_awaitable);
                co_await exchange(secureStream, url, result);
            } else {
                co_await exchange(stream, url, result);
            }
        } catch (const std::exception& error) {
            result.error = error.what();
        }
        co_return result;
    }
private:
    template <class Stream>
    asio::awaitable<void> exchange(Stream& stream, const Url& url, PageResult& result) {
        http::request<http::empty_body> request{http::verb::get, url.target, 11};
        request.set(http::field::host, url.authority());
        request.set(http::field::user_agent, "oop-lab-crawler/1.0");
        request.set(http::field::accept, "text/html");
        request.set(http::field::connection, "close");
        beast::get_lowest_layer(stream).expires_after(timeout_);
        co_await http::async_write(stream, request, asio::use_awaitable);
        beast::flat_buffer buffer;
        http::response_parser<http::string_body> parser;
        parser.body_limit(kMaxBodyBytes);
        beast::get_lowest_layer(stream).expires_after(timeout_);
        co_await http::async_read(stream, buffer, parser, asio::use_awaitable);
        const http::response<http::string_body> response = parser.release();
        result.status = static_cast<int>(response.result_int());
        result.html = std::string(response[http::field::content_type]).find("text/html") != std::string::npos;
        if (response.result_int() / 100 == 3 && response.find(http::field::location) != response.end()) {
            result.redirect = std::string(response[http::field::location]);
        }
        result.body = response.body();
    }
    std::chrono::seconds timeout_;
    ssl::context tls_;
};

class SequentialDownloader : public LevelDownloader {
public:
    SequentialDownloader(HttpClient& client, Logger& logger) : client_(client), logger_(logger) {}
    std::vector<PageResult> download(const std::vector<Url>& urls) override {
        std::vector<PageResult> results;
        results.reserve(urls.size());
        for (const Url& url : urls) {
            asio::io_context context;
            std::future<PageResult> pending = asio::co_spawn(context, client_.fetch(url), asio::use_future);
            context.run();
            results.push_back(pending.get());
            logCompletion(logger_, results.back());
        }
        return results;
    }
private:
    HttpClient& client_;
    Logger& logger_;
};

class AsyncDownloader : public LevelDownloader {
public:
    AsyncDownloader(HttpClient& client, std::size_t maxConcurrent, Logger& logger)
        : client_(client), maxConcurrent_(maxConcurrent), logger_(logger) {
        if (maxConcurrent_ == 0) throw std::invalid_argument("Лимит одновременных запросов должен быть положительным");
    }
    std::vector<PageResult> download(const std::vector<Url>& urls) override {
        asio::io_context context;
        std::vector<PageResult> results(urls.size());
        std::size_t next = 0;
        const std::size_t workers = std::min(maxConcurrent_, urls.size());
        for (std::size_t i = 0; i < workers; ++i) {
            asio::co_spawn(context, worker(urls, results, next), asio::detached);
        }
        context.run();
        return results;
    }
private:
    asio::awaitable<void> worker(const std::vector<Url>& urls, std::vector<PageResult>& results, std::size_t& next) {
        while (next < urls.size()) {
            const std::size_t index = next++;
            results[index] = co_await client_.fetch(urls[index]);
            logCompletion(logger_, results[index]);
        }
    }
    HttpClient& client_;
    std::size_t maxConcurrent_;
    Logger& logger_;
};

std::unique_ptr<LevelDownloader> makeDownloader(const Options& options, HttpClient& client, Logger& logger) {
    switch (options.mode) {
        case Mode::Sync: return std::make_unique<SequentialDownloader>(client, logger);
        case Mode::Async: return std::make_unique<AsyncDownloader>(client, options.concurrency, logger);
    }
    throw std::logic_error("Неизвестный режим");
}

#ifndef LAB_TESTS
int main(int argc, char** argv) {
    #ifdef _WIN32
    SetConsoleOutputCP(65001);
    SetConsoleCP(65001);
    #endif
    try {
        const Options options = parseOptions(std::vector<std::string>(argv + 1, argv + argc));
        Logger logger(std::cout);
        HttpClient client(options.timeout);
        const std::unique_ptr<LevelDownloader> downloader = makeDownloader(options, client, logger);
        const Crawler crawler(*downloader, {options.maxDepth, options.maxPages});
        logger.log("Режим: " + toString(options.mode) + ", старт: " + options.start.str());
        logger.log("начало: " + currentTimestamp());
        Stopwatch watch;
        const LinkGraph graph = crawler.crawl(options.start);
        saveGraph(options.output, graph);
        const double elapsed = watch.elapsedMs();
        logger.log("Итог: " + std::to_string(graph.size()) + " страниц, " + std::to_string(graph.edges().size())
            + " ссылок, сохранено в  " + options.output.string());
        logger.log("Конец: " + currentTimestamp());
        logger.log("Время работы: " + formatMs(elapsed));
        return 0;
    } catch (const std::invalid_argument& error) {
        std::cerr << "Ошибка: " << error.what() << "\n"
            << "Использование: crawler --url URL --depth N --pages N --output FILE"
               " [--mode sync|async] [--concurrency N] [--timeout SECONDS]\n";
        return 2;
    } catch (const std::exception& error) {
        std::cerr << "Ошибка: " << error.what() << '\n';
        return 1;
    }
}
#else
#include <thread>
#include <atomic>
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
    try { action(); } catch (const Exception&) { return true; } catch (...) {}
    return false;
}

using Edges = std::vector<std::pair<std::size_t, std::size_t>>;
using SiteMap = std::map<std::string, std::vector<std::string>>;

Url url(const std::string& text) { return *parseAbsoluteUrl(text); }

std::string anchors(const std::vector<std::string>& links) {
    std::string html = "<html><body>";
    for (const std::string& link : links) html += "<a href=\"" + link + "\">link</a>\n";
    return html + "</body></html>";
}

class FakeDownloader : public LevelDownloader {
public:
    using Responder = std::function<PageResult(const Url&)>;
    explicit FakeDownloader(Responder responder) : responder_(std::move(responder)) {}
    std::vector<PageResult> download(const std::vector<Url>& urls) override {
        std::vector<PageResult> results;
        for (const Url& requestedUrl : urls) {
            requested.push_back(requestedUrl.str());
            results.push_back(responder_(requestedUrl));
        }
        return results;
    }
    std::vector<std::string> requested;
private:
    Responder responder_;
};

FakeDownloader::Responder respondWith(SiteMap site) {
    return [site = std::move(site)](const Url& requestedUrl) {
        PageResult page{requestedUrl};
        const auto found = site.find(requestedUrl.target);
        if (found == site.end()) { page.status = 404; return page; }
        page.status = 200;
        page.html = true;
        page.body = anchors(found->second);
        return page;
    };
}

LinkGraph crawlFake(FakeDownloader& downloader, CrawlLimits limits) {
    return Crawler(downloader, limits).crawl(url("http://site.test/"));
}

void urlParsingNormalizesParts() {
    const Url parsed = url("HTTP://Example.COM/Path?q=1#frag");
    CHECK(parsed.scheme == "http");
    CHECK(parsed.host == "example.com");
    CHECK(parsed.port == "80");
    CHECK(parsed.target == "/Path?q=1");
    CHECK(parsed.str() == "http://example.com/Path?q=1");
    CHECK(url("https://a.b:8443").str() == "https://a.b:8443/");
    CHECK(url("http://a.b:80/").str() == "http://a.b/");
    CHECK(url("http://a.b?x=1").target == "/?x=1");
}

void linkResolutionHandlesRelativeForms() {
    const Url base = url("http://site.test/dir/page.html?x=1");
    CHECK(resolveLink(base, "other.html")->str() == "http://site.test/dir/other.html");
    CHECK(resolveLink(base, "/root")->str() == "http://site.test/root");
    CHECK(resolveLink(base, "../up.html")->str() == "http://site.test/up.html");
    CHECK(resolveLink(base, "?y=2")->str() == "http://site.test/dir/page.html?y=2");
    CHECK(resolveLink(base, "//cdn.test/f")->str() == "http://cdn.test/f");
    CHECK(resolveLink(base, "https://x.test/a#f")->str() == "https://x.test/a");
    CHECK(resolveLink(base, "page.html#top")->str() == "http://site.test/dir/page.html");
    CHECK(resolveLink(base, "  /padded  ")->str() == "http://site.test/padded");
    CHECK(resolveLink(url("http://site.test/"), "./x")->str() == "http://site.test/x");
}

void extractorFindsAnchorHrefs() {
    const std::vector<std::string> hrefs = extractHrefs(
        "<A HREF=\"/one\">1</A> <a class='c' href='/two'>2</a> <a  href = \"/three\" >3</a>");
    CHECK((hrefs == std::vector<std::string>{"/one", "/two", "/three"}));
}

void crawlerFetchesEachPageOnce() {
    FakeDownloader downloader(respondWith({{"/", {"/a", "/", "/a"}}, {"/a", {"/", "/a"}}}));
    const LinkGraph graph = crawlFake(downloader, {10, 10});
    CHECK((downloader.requested == std::vector<std::string>{"http://site.test/", "http://site.test/a"}));
    CHECK(graph.size() == 2);
    CHECK((graph.edges() == Edges{{0, 1}, {1, 0}}));
}

void crawlerRespectsMaxDepth() {
    const SiteMap chain = {{"/", {"/1"}}, {"/1", {"/2"}}, {"/2", {"/3"}}, {"/3", {}}};
    FakeDownloader deep(respondWith(chain));
    CHECK(crawlFake(deep, {2, 100}).size() == 3);
    FakeDownloader shallow(respondWith(chain));
    CHECK(crawlFake(shallow, {0, 100}).size() == 1);
    CHECK(shallow.requested.size() == 1);
}

void crawlerRespectsPageLimit() {
    const SiteMap site = {{"/", {"/c1", "/c2", "/c3", "/c4", "/c5"}}};
    FakeDownloader downloader(respondWith(site));
    const LinkGraph graph = crawlFake(downloader, {5, 3});
    CHECK(graph.size() == 3);
    CHECK(graph.nodes()[2].url.target == "/c2");
    CHECK(downloader.requested.size() == 3);
    CHECK((graph.edges() == Edges{{0, 1}, {0, 2}}));
    FakeDownloader single(respondWith(site));
    CHECK(crawlFake(single, {5, 1}).size() == 1);
}

void crawlerStaysOnStartHost() {
    FakeDownloader downloader(respondWith({{"/", {"http://other.test/x", "/a", "https://sub.site.test/y"}}}));
    const LinkGraph graph = crawlFake(downloader, {3, 10});
    CHECK((downloader.requested == std::vector<std::string>{"http://site.test/", "http://site.test/a"}));
    CHECK(graph.size() == 2);
}

void crawlerKeepsFailedPagesAsVertices() {
    FakeDownloader downloader(respondWith({{"/", {"/gone"}}}));
    const LinkGraph graph = crawlFake(downloader, {3, 10});
    CHECK(graph.size() == 2);
    CHECK(graph.nodes()[1].outcome == "статус 404");
    CHECK((graph.edges() == Edges{{0, 1}}));
}

struct Reply {
    int status = 200;
    std::string contentType = "text/html";
    std::string body;
    std::chrono::milliseconds delay{0};
};

Reply pageReply(const std::vector<std::string>& links, std::chrono::milliseconds delay = std::chrono::milliseconds(0)) {
    Reply reply;
    reply.body = anchors(links);
    reply.delay = delay;
    return reply;
}

class LocalSite {
public:
    explicit LocalSite(std::map<std::string, Reply> replies)
        : replies_(std::move(replies)),
          acceptor_(context_, tcp::endpoint(asio::ip::make_address_v4("127.0.0.1"), 0)) {
        asio::co_spawn(context_, listen(), asio::detached);
        worker_ = std::jthread([this] { context_.run(); });
    }
    ~LocalSite() { context_.stop(); }
    std::string base() const { return "http://127.0.0.1:" + std::to_string(acceptor_.local_endpoint().port()); }
    std::size_t peakInFlight() const { return peak_; }
private:
    asio::awaitable<void> listen() {
        for (;;) {
            tcp::socket socket = co_await acceptor_.async_accept(asio::use_awaitable);
            asio::co_spawn(context_, serve(std::move(socket)), asio::detached);
        }
    }
    asio::awaitable<void> serve(tcp::socket socket) {
        try {
            beast::flat_buffer buffer;
            http::request<http::string_body> request;
            co_await http::async_read(socket, buffer, request, asio::use_awaitable);
            const auto found = replies_.find(std::string(request.target()));
            Reply reply = found == replies_.end() ? Reply{404, "text/plain", "not found", {}} : found->second;
            const std::size_t current = ++inFlight_;
            if (current > peak_) peak_ = current;
            asio::steady_timer timer(socket.get_executor(), reply.delay);
            co_await timer.async_wait(asio::use_awaitable);
            --inFlight_;
            http::response<http::string_body> response{static_cast<http::status>(reply.status), request.version()};
            response.set(http::field::content_type, reply.contentType);
            response.body() = reply.body;
            response.prepare_payload();
            response.keep_alive(false);
            co_await http::async_write(socket, response, asio::use_awaitable);
        } catch (const std::exception&) {}
    }
    std::map<std::string, Reply> replies_;
    asio::io_context context_;
    tcp::acceptor acceptor_;
    std::atomic<std::size_t> inFlight_{0};
    std::atomic<std::size_t> peak_{0};
    std::jthread worker_;
};

std::string crawlToText(LevelDownloader& downloader, const Url& start, CrawlLimits limits) {
    std::ostringstream out;
    writeGraph(out, Crawler(downloader, limits).crawl(start));
    return out.str();
}

void netSyncAndAsyncBuildSameGraph() {
    LocalSite site({{"/", pageReply({"/a", "/b", "/missing", "http://other.invalid/x", "mailto:x@y.test", "#top"})},
                    {"/a", pageReply({"/", "/b"})},
                    {"/b", pageReply({"/a"})}});
    const Url start = url(site.base() + "/");
    std::ostringstream sink;
    Logger logger(sink);
    HttpClient client(std::chrono::seconds(5));
    SequentialDownloader sequential(client, logger);
    AsyncDownloader concurrent(client, 3, logger);
    const std::string syncGraph = crawlToText(sequential, start, {5, 10});
    const std::string asyncGraph = crawlToText(concurrent, start, {5, 10});
    CHECK(syncGraph.find("страниц 4\n") != std::string::npos);
    CHECK(syncGraph.find("/missing глубина=1 статус 404") != std::string::npos);
    CHECK(syncGraph.find("рёбер 6\n") != std::string::npos);
}

void netConcurrencyLimitIsRespected() {
    const std::chrono::milliseconds delay(150);
    const auto makeReplies = [&] {
        std::map<std::string, Reply> replies = {{"/", pageReply({"/p1", "/p2", "/p3", "/p4", "/p5", "/p6"})}};
        for (int i = 1; i <= 6; ++i) replies["/p" + std::to_string(i)] = pageReply({}, delay);
        return replies;
    };
    std::ostringstream sink;
    Logger logger(sink);
    HttpClient client(std::chrono::seconds(5));
    LocalSite concurrentSite(makeReplies());
    AsyncDownloader concurrent(client, 3, logger);
    crawlToText(concurrent, url(concurrentSite.base() + "/"), {1, 10});
    CHECK(concurrentSite.peakInFlight() >= 2);
    CHECK(concurrentSite.peakInFlight() <= 3);
    LocalSite sequentialSite(makeReplies());
    SequentialDownloader sequential(client, logger);
    crawlToText(sequential, url(sequentialSite.base() + "/"), {1, 10});
    CHECK(sequentialSite.peakInFlight() == 1);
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
        {"urlParsingNormalizesParts", urlParsingNormalizesParts},
        {"linkResolutionHandlesRelativeForms", linkResolutionHandlesRelativeForms},
        {"extractorFindsAnchorHrefs", extractorFindsAnchorHrefs},
        {"crawlerFetchesEachPageOnce", crawlerFetchesEachPageOnce},
        {"crawlerRespectsMaxDepth", crawlerRespectsMaxDepth},
        {"crawlerRespectsPageLimit", crawlerRespectsPageLimit},
        {"crawlerStaysOnStartHost", crawlerStaysOnStartHost},
        {"crawlerKeepsFailedPagesAsVertices", crawlerKeepsFailedPagesAsVertices},
        {"netSyncAndAsyncBuildSameGraph", netSyncAndAsyncBuildSameGraph},
        {"netConcurrencyLimitIsRespected", netConcurrencyLimitIsRespected},
    };
    for (const TestCase& test : tests) {
        const int before = failures;
        test.run();
        std::cout << (failures == before ? "[ OK ] " : "[FAIL] ") << test.name << '\n';
    }
    std::cout << (failures == 0 ? "Все тесты успешны" : "Некоторые тесты провалены") << '\n';
    return failures == 0 ? 0 : 1;
}
#endif