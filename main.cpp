#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <cmath>
#include <cstdlib>
#include <cstdint>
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
#include <clocale>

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

std::vector<Note> loadNotes(const std::string& path) {
    std::ifstream in(path);
    if (!in) throw std::runtime_error("Не удалось открыть файл нот: " + path);

    std::vector<Note> notes;
    Note note;
    while (in >> note.midi >> note.startMs >> note.durationMs >> note.volume) {
        if (note.midi < 0 || note.midi > 127)
            throw std::runtime_error("MIDI-номер должен быть от 0 до 127");
        if (note.volume < 0.0 || note.volume > 1.0)
            throw std::runtime_error("Громкость должна быть в диапазоне от 0 до 1");
        if (note.durationMs == 0)
            throw std::runtime_error("Продолжительность ноты должна быть положительной");
        notes.push_back(note);
    }
    if (!in.eof()) throw std::runtime_error("Ошибка чтения файла нот");
    if (notes.empty()) throw std::runtime_error("Файл не содержит нот");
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
}

int main(int argc, char* argv[]) {
    setlocale(LC_ALL, "Russian");

    try {
        if (argc != 6) {
            std::cout << "Использование: synthesizer <notes.txt> <output.wav> <sample_rate> <threads> <mode>\n"
                      << "mode: 1 - последовательно, 2 - многопоточно без общей записи, 3 - многопоточно с mutex\n";
            return 1;
        }

        Config cfg;
        cfg.input = argv[1];
        cfg.output = argv[2];
        cfg.sampleRate = std::stoi(argv[3]);
        cfg.threads = static_cast<unsigned>(std::stoul(argv[4]));
        cfg.mode = std::stoi(argv[5]);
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

        std::vector<std::int64_t> mixed(sampleCount, 0);
        const unsigned workerCount = std::min<unsigned>(cfg.threads, static_cast<unsigned>(notes.size()));

        if (cfg.mode == 1) {
            for (const auto& note : notes) addNoteToBuffer(note, mixed, cfg.sampleRate);
        } else if (cfg.mode == 2) {
            std::vector<std::vector<std::int64_t>> local(workerCount,
                std::vector<std::int64_t>(sampleCount, 0));
            std::vector<std::thread> workers;
            for (unsigned t = 0; t < workerCount; ++t) {
                workers.emplace_back([&, t] {
                    for (std::size_t i = t; i < notes.size(); i += workerCount)
                        addNoteToBuffer(notes[i], local[t], cfg.sampleRate);
                });
            }
            for (auto& worker : workers) worker.join();
            for (unsigned t = 0; t < workerCount; ++t)
                for (std::size_t i = 0; i < sampleCount; ++i)
                    mixed[i] += local[t][i];
        } else {
            std::mutex bufferMutex;
            std::vector<std::thread> workers;
            for (unsigned t = 0; t < workerCount; ++t) {
                workers.emplace_back([&, t] {
                    for (std::size_t noteIndex = t; noteIndex < notes.size(); noteIndex += workerCount) {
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
                });
            }
            for (auto& worker : workers) worker.join();
        }

        std::int64_t maxAmplitude = 0;
        std::vector<std::int16_t> pcm(sampleCount);
        for (std::size_t i = 0; i < sampleCount; ++i) {
            maxAmplitude = std::max(maxAmplitude, static_cast<std::int64_t>(
                mixed[i] == std::numeric_limits<std::int64_t>::min()
                    ? std::numeric_limits<std::int64_t>::max() : std::llabs(mixed[i])));
            std::int64_t clipped = mixed[i];
            if (clipped < -32768) clipped = -32768;
            if (clipped > 32767) clipped = 32767;
            pcm[i] = static_cast<std::int16_t>(clipped);
        }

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
        } catch (const std::exception& e) {
            std::cerr << "Error: " << e.what() << "\n";
    return 1;
}
    return 0;
}
