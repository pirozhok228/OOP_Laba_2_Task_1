#include <algorithm>
#include <chrono>
#include <clocale>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <ctime>
#include <exception>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <limits>
#include <mutex>
#include <sstream>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

class Logger {
public:
    enum class Level { Debug, Info, Warn, Error };

    static Logger& instance() {
        static Logger logger;
        return logger;
    }

    void open(const std::string& path) {
        std::lock_guard<std::mutex> lock(mutex_);
        file_.open(path, std::ios::app);
        if (!file_) std::cerr << "Предупреждение: не удалось открыть лог-файл " << path << "\n";
    }

    void setLevel(Level level) { level_ = level; }

    template <typename... Args>
    void log(Level level, Args&&... args) {
        if (level < level_) return;
        std::ostringstream msg;
        int expand[] = {0, ((void)(msg << args), 0)...};
        (void)expand;

        const auto now = std::chrono::system_clock::now();
        const std::time_t t = std::chrono::system_clock::to_time_t(now);
        const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
            now.time_since_epoch()).count() % 1000;

        std::ostringstream line;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            line << std::put_time(std::localtime(&t), "%Y-%m-%d %H:%M:%S")
                 << '.' << std::setfill('0') << std::setw(3) << ms
                 << " [" << levelName(level) << "] [thread "
                 << std::this_thread::get_id() << "] " << msg.str() << '\n';
            std::cerr << line.str();
            if (file_) { file_ << line.str(); file_.flush(); }
        }
    }

    template <typename... A> void debug(A&&... a) { log(Level::Debug, std::forward<A>(a)...); }
    template <typename... A> void info (A&&... a) { log(Level::Info,  std::forward<A>(a)...); }
    template <typename... A> void warn (A&&... a) { log(Level::Warn,  std::forward<A>(a)...); }
    template <typename... A> void error(A&&... a) { log(Level::Error, std::forward<A>(a)...); }

private:
    static const char* levelName(Level l) {
        switch (l) {
            case Level::Debug: return "DEBUG";
            case Level::Info:  return "INFO ";
            case Level::Warn:  return "WARN ";
            default:           return "ERROR";
        }
    }
    std::mutex mutex_;
    std::ofstream file_;
    Level level_ = Level::Debug;
};

#define LOG_DEBUG(...) Logger::instance().debug(__VA_ARGS__)
#define LOG_INFO(...)  Logger::instance().info(__VA_ARGS__)
#define LOG_WARN(...)  Logger::instance().warn(__VA_ARGS__)
#define LOG_ERROR(...) Logger::instance().error(__VA_ARGS__)

struct Note {
    int midi = 0;
    std::uint64_t startMs = 0;
    std::uint64_t durationMs = 0;
    double volume = 0.0;
};

struct Config {
    int sampleRate = 44100;
    unsigned threads = std::thread::hardware_concurrency();
    int mode = 1;
    std::string input;
    std::string output;
};

static const char* modeName(int mode) {
    switch (mode) {
        case 1: return "последовательно";
        case 2: return "многопоточно, локальные буферы";
        default: return "многопоточно, общий буфер + mutex";
    }
}

std::vector<Note> loadNotes(const std::string& path) {
    LOG_INFO("Чтение файла нот: ", path);
    std::ifstream in(path);
    if (!in) throw std::runtime_error("Не удалось открыть файл нот: " + path);

    std::vector<Note> notes;
    Note note;
    while (in >> note.midi >> note.startMs >> note.durationMs >> note.volume) {
        if (note.midi < 0 || note.midi > 127)
            throw std::runtime_error("MIDI-номер должен быть от 0 до 127 (нота №" +
                                     std::to_string(notes.size() + 1) + ")");
        if (note.volume < 0.0 || note.volume > 1.0)
            throw std::runtime_error("Громкость должна быть в диапазоне от 0 до 1 (нота №" +
                                     std::to_string(notes.size() + 1) + ")");
        if (note.durationMs == 0)
            throw std::runtime_error("Продолжительность ноты должна быть положительной (нота №" +
                                     std::to_string(notes.size() + 1) + ")");
        notes.push_back(note);
        LOG_DEBUG("Нота №", notes.size(), ": midi=", note.midi, " start=", note.startMs,
                  " ms, duration=", note.durationMs, " ms, volume=", note.volume);
    }
    if (!in.eof()) throw std::runtime_error("Ошибка чтения файла нот (неверный формат после ноты №" +
                                            std::to_string(notes.size()) + ")");
    if (notes.empty()) throw std::runtime_error("Файл не содержит нот");
    LOG_INFO("Загружено нот: ", notes.size());
    return notes;
}

std::uint64_t msToSample(std::uint64_t ms, int sampleRate) {
    if (ms > (std::numeric_limits<std::uint64_t>::max() / static_cast<std::uint64_t>(sampleRate)))
        throw std::overflow_error("Слишком большое время композиции");
    return (ms * static_cast<std::uint64_t>(sampleRate)) / 1000;
}

double noteFrequency(int midi) {
    return 440.0 * std::pow(2.0, (midi - 69) / 12.0);
}

std::int64_t noteSample(const Note& note, std::uint64_t sampleIndex,
                        std::uint64_t noteStart, int sampleRate) {
    const double t = static_cast<double>(sampleIndex - noteStart) / sampleRate;
    const double value = 32767.0 * note.volume *
        std::sin(2.0 * 3.14159265358979323846 * noteFrequency(note.midi) * t);
    return static_cast<std::int64_t>(std::llround(value));
}

void addNoteToBuffer(const Note& note, std::vector<std::int64_t>& buffer, int sampleRate) {
    const std::uint64_t start = msToSample(note.startMs, sampleRate);
    const std::uint64_t end = msToSample(note.startMs + note.durationMs, sampleRate);
    const std::uint64_t safeEnd = std::min<std::uint64_t>(end, buffer.size());
    for (std::uint64_t i = start; i < safeEnd; ++i)
        buffer[static_cast<std::size_t>(i)] += noteSample(note, i, start, sampleRate);
}

void writeWav(const std::string& path, const std::vector<std::int16_t>& samples, int sampleRate) {
    LOG_INFO("Запись WAV-файла: ", path, " (", samples.size(), " отсчётов)");
    std::ofstream out(path, std::ios::binary);
    if (!out) throw std::runtime_error("Не удалось создать WAV-файл: " + path);

    const std::uint32_t dataSize = static_cast<std::uint32_t>(samples.size() * sizeof(std::int16_t));
    const std::uint32_t riffSize = 36 + dataSize;
    const std::uint16_t audioFormat = 1, channels = 1, bitsPerSample = 16;
    const std::uint32_t byteRate = static_cast<std::uint32_t>(sampleRate) * channels * bitsPerSample / 8;
    const std::uint16_t blockAlign = channels * bitsPerSample / 8;

    auto write16 = [&](std::uint16_t value) {
        out.put(static_cast<char>(value & 0xff));
        out.put(static_cast<char>((value >> 8) & 0xff));
    };
    auto write32 = [&](std::uint32_t value) {
        write16(static_cast<std::uint16_t>(value & 0xffff));
        write16(static_cast<std::uint16_t>((value >> 16) & 0xffff));
    };

    out.write("RIFF", 4); write32(riffSize);
    out.write("WAVE", 4);
    out.write("fmt ", 4); write32(16);
    write16(audioFormat); write16(channels);
    write32(static_cast<std::uint32_t>(sampleRate));
    write32(byteRate); write16(blockAlign); write16(bitsPerSample);
    out.write("data", 4); write32(dataSize);
    for (std::int16_t sample : samples) write16(static_cast<std::uint16_t>(sample));
    if (!out) throw std::runtime_error("Ошибка записи WAV-файла");
    LOG_INFO("WAV-файл записан, размер данных: ", dataSize, " байт");
}

int main(int argc, char* argv[]) {
    setlocale(LC_ALL, "Russian");

    try {
        if (argc != 6) {
            std::cout << "Использование: synthesizer <notes.txt> <output.wav> <sample_rate> <threads> <mode>\n"
                      << "mode: 1 - последовательно, 2 - многопоточно без общей записи, 3 - многопоточно с mutex\n"
                      << "Лог дублируется в файл <output.wav>.log\n";
            return 1;
        }

        Config cfg;
        cfg.input = argv[1];
        cfg.output = argv[2];

        Logger::instance().open("../../output.log");
        LOG_INFO("===== Запуск синтезатора =====");

        cfg.sampleRate = std::stoi(argv[3]);
        cfg.threads = static_cast<unsigned>(std::stoul(argv[4]));
        cfg.mode = std::stoi(argv[5]);
        LOG_INFO("Параметры: input=", cfg.input, ", output=", cfg.output,
                 ", sampleRate=", cfg.sampleRate, ", threads=", cfg.threads,
                 ", mode=", cfg.mode, " (", modeName(cfg.mode), ")");
        if (cfg.sampleRate <= 0 || cfg.threads == 0 || cfg.mode < 1 || cfg.mode > 3)
            throw std::runtime_error("Некорректные параметры запуска");

        const auto wallStart = std::chrono::system_clock::now();
        const auto programStart = std::chrono::steady_clock::now();
        const auto notes = loadNotes(cfg.input);

        std::uint64_t durationMs = 0;
        for (const auto& n : notes) {
            if (n.startMs > std::numeric_limits<std::uint64_t>::max() - n.durationMs)
                throw std::overflow_error("Переполнение времени ноты");
            durationMs = std::max(durationMs, n.startMs + n.durationMs);
        }
        const std::uint64_t sampleCount64 = msToSample(durationMs, cfg.sampleRate);
        if (sampleCount64 > std::numeric_limits<std::size_t>::max() ||
            sampleCount64 > (std::numeric_limits<std::uint32_t>::max() - 36) / 2)
            throw std::runtime_error("Композиция слишком большая для WAV-файла");
        const std::size_t sampleCount = static_cast<std::size_t>(sampleCount64);
        LOG_INFO("Длительность композиции: ", durationMs, " ms, отсчётов: ", sampleCount);

        std::vector<std::int64_t> mixed(sampleCount, 0);
        const unsigned workerCount = std::min<unsigned>(cfg.threads, static_cast<unsigned>(notes.size()));
        if (workerCount < cfg.threads)
            LOG_WARN("Потоков запрошено ", cfg.threads, ", но нот только ", notes.size(),
                     "; будет использовано ", workerCount);

        const auto synthStart = std::chrono::steady_clock::now();
        LOG_INFO("Начало синтеза (режим ", cfg.mode, ", потоков: ",
                 cfg.mode == 1 ? 1u : workerCount, ")");

        std::mutex errMutex;
        std::exception_ptr firstError;
        auto runWorker = [&](unsigned t, auto&& body) {
            const auto t0 = std::chrono::steady_clock::now();
            std::size_t processed = 0;
            LOG_DEBUG("Поток ", t, " запущен");
            try {
                processed = body();
            } catch (const std::exception& e) {
                LOG_ERROR("Поток ", t, " завершился с ошибкой: ", e.what());
                std::lock_guard<std::mutex> lock(errMutex);
                if (!firstError) firstError = std::current_exception();
                return;
            }
            const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now() - t0).count();
            LOG_INFO("Поток ", t, " завершён: нот обработано ", processed, ", время ", ms, " ms");
        };

        if (cfg.mode == 1) {
            std::size_t idx = 0;
            for (const auto& note : notes) {
                addNoteToBuffer(note, mixed, cfg.sampleRate);
                LOG_DEBUG("Обработана нота ", ++idx, " из ", notes.size());
            }
        } else if (cfg.mode == 2) {
            LOG_DEBUG("Выделение локальных буферов: ", workerCount, " x ",
                      sampleCount * sizeof(std::int64_t) / 1024, " КБ");
            std::vector<std::vector<std::int64_t>> local(workerCount,
                std::vector<std::int64_t>(sampleCount, 0));
            std::vector<std::thread> workers;
            for (unsigned t = 0; t < workerCount; ++t) {
                workers.emplace_back([&, t] {
                    runWorker(t, [&]() -> std::size_t {
                        std::size_t cnt = 0;
                        for (std::size_t i = t; i < notes.size(); i += workerCount, ++cnt)
                            addNoteToBuffer(notes[i], local[t], cfg.sampleRate);
                        return cnt;
                    });
                });
            }
            for (auto& worker : workers) worker.join();
            if (firstError) std::rethrow_exception(firstError);

            LOG_INFO("Слияние локальных буферов");
            for (unsigned t = 0; t < workerCount; ++t)
                for (std::size_t i = 0; i < sampleCount; ++i)
                    mixed[i] += local[t][i];
        } else {
            std::mutex bufferMutex;
            std::vector<std::thread> workers;
            for (unsigned t = 0; t < workerCount; ++t) {
                workers.emplace_back([&, t] {
                    runWorker(t, [&]() -> std::size_t {
                        std::size_t cnt = 0;
                        for (std::size_t noteIndex = t; noteIndex < notes.size();
                             noteIndex += workerCount, ++cnt) {
                            const Note& note = notes[noteIndex];
                            const std::uint64_t start = msToSample(note.startMs, cfg.sampleRate);
                            const std::uint64_t end = std::min<std::uint64_t>(
                                msToSample(note.startMs + note.durationMs, cfg.sampleRate), mixed.size());
                            for (std::uint64_t i = start; i < end; ++i) {
                                const auto value = noteSample(note, i, start, cfg.sampleRate);
                                std::lock_guard<std::mutex> lock(bufferMutex);
                                mixed[static_cast<std::size_t>(i)] += value;
                            }
                        }
                        return cnt;
                    });
                });
            }
            for (auto& worker : workers) worker.join();
            if (firstError) std::rethrow_exception(firstError);
        }

        const auto synthMs = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - synthStart).count();
        LOG_INFO("Синтез завершён за ", synthMs, " ms");

        std::int64_t maxAmplitude = 0;
        std::size_t clippedSamples = 0;
        std::vector<std::int16_t> pcm(sampleCount);
        for (std::size_t i = 0; i < sampleCount; ++i) {
            maxAmplitude = std::max(maxAmplitude, static_cast<std::int64_t>(
                mixed[i] == std::numeric_limits<std::int64_t>::min()
                    ? std::numeric_limits<std::int64_t>::max() : std::llabs(mixed[i])));
            std::int64_t clipped = mixed[i];
            if (clipped < -32768) { clipped = -32768; ++clippedSamples; }
            else if (clipped > 32767) { clipped = 32767; ++clippedSamples; }
            pcm[i] = static_cast<std::int16_t>(clipped);
        }
        if (clippedSamples > 0)
            LOG_WARN("Клиппинг: ограничено отсчётов ", clippedSamples, " из ", sampleCount,
                     ", максимальная амплитуда ", maxAmplitude);
        else
            LOG_INFO("Клиппинга нет, максимальная амплитуда ", maxAmplitude);

        writeWav(cfg.output, pcm, cfg.sampleRate);
        const auto programEnd = std::chrono::steady_clock::now();
        const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
            programEnd - programStart).count();

        std::cout << "Start: " << std::chrono::system_clock::to_time_t(wallStart) << "\n";
        std::cout << "Mode: " << cfg.mode << "\n";
        std::cout << "Number of notes: " << notes.size() << "\n";
        std::cout << "Composition duration: " << durationMs << " ms\n";
        std::cout << "Sample rate: " << cfg.sampleRate << " Hz\n";
        std::cout << "Number of samples: " << sampleCount << "\n";
        std::cout << "Maximum amplitude before clipping: " << maxAmplitude << "\n";
        std::cout << "End: " << std::chrono::system_clock::to_time_t(std::chrono::system_clock::now()) << "\n";
        std::cout << "File saved: " << cfg.output << "\n";
        std::cout << "Execution time: " << elapsed << " ms\n";

        LOG_INFO("===== Завершено успешно, общее время ", elapsed, " ms =====");
    } catch (const std::exception& e) {
        LOG_ERROR("Критическая ошибка: ", e.what());
        std::cerr << "Error: " << e.what() << "\n";
        return 1;
    }
    return 0;
}