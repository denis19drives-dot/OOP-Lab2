import argparse
import os
import random
import re
import statistics
import subprocess
import tempfile
import threading
import time
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer


ELAPSED_RE = re.compile(r"(?:Время работы|Elapsed):\s*([\d.]+)\s*мс")
LOST_RE = re.compile(r"lost\s+(\d+)")


def run(command):
    result = subprocess.run(command, capture_output=True, text=True, encoding="utf-8", errors="replace", check=True)
    elapsed_match = re.search(r"(?:Время работы|Elapsed):\s*([\d.]+)\s*(?:ms|мс)", result.stdout)
    if not elapsed_match:
        print("STDOUT:", result.stdout)
        print("STDERR:", result.stderr)
        raise RuntimeError("Не нашёл 'Время работы: ... ms' в выводе программы")
    elapsed = float(elapsed_match.group(1))
    lost = sum(int(value) for value in re.findall(r"lost (\d+)", result.stdout))
    return elapsed, lost

REPORT = []

def say(text):
    print(text)
    REPORT.append(text)

def save_report(path):
    with open(path, "w", encoding="utf-8") as file:
        file.write("\n".join(REPORT) + "\n")
    print(f"отчёт сохранён в {path}")


def print_table(header, rows):
    widths = [max(len(str(row[i])) for row in [header] + rows) for i in range(len(header))]
    for row in [header] + rows:
        say("  ".join(str(cell).ljust(widths[i]) for i, cell in enumerate(row)))


def make_images(directory, count, size):
    table = bytes(60 + index * 140 // 256 for index in range(256))
    paths = []
    for number in range(count):
        path = os.path.join(directory, f"image_{number}.ppm")
        with open(path, "wb") as file:
            file.write(f"P6\n{size} {size}\n255\n".encode())
            file.write(random.randbytes(size * size * 3).translate(table))
        paths.append(path)
    return paths


def research_contrast(args):
    with tempfile.TemporaryDirectory() as directory:
        images = make_images(directory, args.images, args.size)
        output = os.path.join(directory, "out")
        say(f"изображений: {args.images} x {args.size}x{args.size}, повторов: {args.repeats}")
        cases = [("seq", 1)] + [
            (mode, threads) for mode in ("unsafe", "sync") for threads in args.threads
        ]
        rows, baseline = [], None
        for mode, threads in cases:
            command = [
                args.binary, "--mode", mode, "--threads", str(threads),
                "--output", output,
            ] + images
            runs = [run(command) for _ in range(args.repeats)]
            median = statistics.median(elapsed for elapsed, _ in runs)
            if baseline is None:
                baseline = median
            rows.append((
                mode, threads, f"{median:.1f}",
                f"{baseline / median:.2f}",
                max(lost for _, lost in runs),
            ))
        print_table(
            ("режим", "потоки", "медиана мс", "ускорение", "потеряно обновлений"), rows
        )
        correct = [row for row in rows if row[4] == 0]
        best = min(correct, key=lambda row: float(row[2]))
        say(
            f"быстрейшая корректная конфигурация (без потерь): "
            f"режим={best[0]}, потоки={best[1]}, {best[2]} мс"
        )
        say(
            "строки unsafe с потерями > 0 быстры, но дают неверную "
            "гистограмму, поэтому не могут быть выбраны"
        )
    save_report(args.report)


def make_handler(pages, delay):
    class Handler(BaseHTTPRequestHandler):
        def do_GET(self):
            time.sleep(delay)
            number = 0 if self.path == "/" else (
                int(self.path[2:]) if self.path[2:].isdigit() else -1
            )
            if not 0 <= number < pages:
                self.send_response(404)
                self.end_headers()
                return
            targets = set()
            for offset in (1, 2, 3):
                t = (number + offset) % pages
                if t != number:
                    targets.add(t)
            body = "<html><body>" + " ".join(
                f'<a href="/p{t}">p{t}</a>' for t in sorted(targets)
            ) + "</body></html>"
            data = body.encode()
            self.send_response(200)
            self.send_header("Content-Type", "text/html")
            self.send_header("Content-Length", str(len(data)))
            self.end_headers()
            self.wfile.write(data)

        def log_message(self, *_):
            pass

    return Handler


def research_crawler(args):
    server = ThreadingHTTPServer(
        ("127.0.0.1", 0), make_handler(args.pages, args.delay / 1000)
    )
    server.daemon_threads = True
    threading.Thread(target=server.serve_forever, daemon=True).start()
    url = f"http://127.0.0.1:{server.server_address[1]}/"
    say(
        f"страниц: {args.pages}, задержка сервера: {args.delay} мс, "
        f"повторов: {args.repeats}"
    )
    with tempfile.TemporaryDirectory() as directory:
        cases = [("sync", 1)] + [
            ("async", concurrency) for concurrency in args.concurrency
        ]
        rows, baseline, graphs = [], None, set()
        for mode, concurrency in cases:
            output = os.path.join(directory, "graph.txt")
            command = [
                args.binary, "--url", url, "--depth", "50",
                "--pages", str(args.pages), "--mode", mode,
                "--concurrency", str(concurrency), "--output", output,
            ]
            times = []
            for _ in range(args.repeats):
                times.append(run(command)[0])
                with open(output, encoding="utf-8") as file:
                    graphs.add(file.read())
            median = statistics.median(times)
            if baseline is None:
                baseline = median
            rows.append((mode, concurrency, f"{median:.1f}", f"{baseline / median:.2f}"))
        print_table(("режим", "параллельность", "медиана мс", "ускорение"), rows)
        say("графы идентичны во всех запусках: " + ("да" if len(graphs) == 1 else "НЕТ"))
        best = min(rows, key=lambda row: float(row[2]))
        say(
            f"быстрейшая конфигурация: режим={best[0]}, "
            f"параллельность={best[1]}, {best[2]} мс"
        )
    save_report(args.report)
    server.shutdown()


def serve(args):
    server = ThreadingHTTPServer(
        ("127.0.0.1", args.port), make_handler(args.pages, args.delay / 1000)
    )
    server.daemon_threads = True
    print(
        f"раздаю {args.pages} страниц на http://127.0.0.1:{args.port}/ "
        f"с задержкой {args.delay} мс (Ctrl+C для остановки)"
    )
    try:
        server.serve_forever()
    except KeyboardInterrupt:
        server.shutdown()


def main():
    parser = argparse.ArgumentParser(description="Исследования для лабы 2")
    commands = parser.add_subparsers(dest="command", required=True)

    contrast = commands.add_parser("contrast")
    contrast.add_argument("--binary", default="./contrast")
    contrast.add_argument("--size", type=int, default=500)
    contrast.add_argument("--images", type=int, default=100)
    contrast.add_argument("--threads", type=int, nargs="+", default=[1, 2, 4, 8])
    contrast.add_argument("--repeats", type=int, default=5)
    contrast.add_argument("--report", default="research_contrast.txt")
    contrast.set_defaults(handler=research_contrast)

    crawler = commands.add_parser("crawler")
    crawler.add_argument("--binary", default="./crawler")
    crawler.add_argument("--pages", type=int, default=100)
    crawler.add_argument("--delay", type=int, default=50)
    crawler.add_argument("--concurrency", type=int, nargs="+", default=[2, 4, 8, 16, 32])
    crawler.add_argument("--repeats", type=int, default=3)
    crawler.add_argument("--report", default="research_crawler.txt")
    crawler.set_defaults(handler=research_crawler)

    server = commands.add_parser("serve")
    server.add_argument("--port", type=int, default=8000)
    server.add_argument("--pages", type=int, default=100)
    server.add_argument("--delay", type=int, default=50)
    server.set_defaults(handler=serve)

    args = parser.parse_args()
    args.handler(args)


if __name__ == "__main__":
    main()