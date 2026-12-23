#include "render.h"

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QTemporaryFile>

#include <sndfile.h>

#include <algorithm>
#include <cmath>
#include <utility>
#include <vector>

namespace render {

namespace {

struct OutFormat {
    int format = 0;
    const char *name = "";
};

OutFormat formatFor(const QString &path) {
    const QString ext = QFileInfo(path).suffix().toLower();
    if (ext == "wav")
        return {SF_FORMAT_WAV | SF_FORMAT_FLOAT, "wav"};
    if (ext == "w64")
        return {SF_FORMAT_W64 | SF_FORMAT_FLOAT, "w64"};
    if (ext == "flac")
        return {SF_FORMAT_FLAC | SF_FORMAT_PCM_24, "flac"};
    if (ext == "aiff" || ext == "aif")
        return {SF_FORMAT_AIFF | SF_FORMAT_FLOAT, "aiff"};
    if (ext == "caf")
        return {SF_FORMAT_CAF | SF_FORMAT_FLOAT, "caf"};
    if (ext == "ogg" || ext == "oga")
        return {SF_FORMAT_OGG | SF_FORMAT_VORBIS, "ogg"};
    if (ext == "mp3")
        return {SF_FORMAT_MPEG | SF_FORMAT_MPEG_LAYER_III, "mp3"};
    return {};
}

bool storesOvers(int format) {
    const int sub = format & SF_FORMAT_SUBMASK;
    return sub == SF_FORMAT_FLOAT || sub == SF_FORMAT_DOUBLE;
}

dsp::Room roomFromName(const QString &name) {
    if (name == "small room")
        return dsp::Room::Small;
    if (name == "studio")
        return dsp::Room::Studio;
    if (name == "hall")
        return dsp::Room::Hall;
    return dsp::Room::Off;
}

QString sndError(SNDFILE *file) {
    return QString::fromUtf8(sf_strerror(file));
}

struct Snd {
    SNDFILE *p = nullptr;
    ~Snd() {
        if (p)
            sf_close(p);
    }
    int close() {
        if (!p)
            return 0;
        return sf_close(std::exchange(p, nullptr));
    }
};

// Puts `output` in place of any file already there, and puts the old one
// back if the replace fails.
bool commitFile(const QString &partial, const QString &output, QString *error) {
    if (!QFileInfo::exists(output)) {
        if (QFile::rename(partial, output))
            return true;
        *error = QStringLiteral("could not write %1").arg(output);
        return false;
    }
    const QString backup = partial + ".old";
    QFile::remove(backup);
    if (!QFile::rename(output, backup)) {
        *error = QStringLiteral("could not replace %1").arg(output);
        return false;
    }
    if (!QFile::rename(partial, output)) {
        QFile::rename(backup, output);
        *error = QStringLiteral("could not write %1").arg(output);
        return false;
    }
    QFile::remove(backup);
    return true;
}

} // namespace

Settings fromState(const QJsonObject &state) {
    Settings s;
    const QJsonObject bands = state.value("bands").toObject();
    s.left = eq::fromJson(bands.value("L").toArray());
    s.right = bands.contains("R") ? eq::fromJson(bands.value("R").toArray()) : s.left;
    if (state.value("link").toBool(true))
        s.right = s.left;
    s.eq = !state.value("bypass").toBool(false);
    s.width = state.value("width").toDouble(100);
    s.balance = state.value("balance").toDouble(0);
    s.room = roomFromName(state.value("room").toString(QStringLiteral("off")));
    for (const auto &v : state.value("plugins").toArray()) {
        const QJsonObject p = v.toObject();
        Effect effect;
        effect.id = p.value("id").toString();
        effect.on = p.value("on").toBool(true);
        const QJsonObject params = p.value("params").toObject();
        for (auto it = params.begin(); it != params.end(); ++it)
            effect.values.insert(it.key(), float(it.value().toDouble()));
        if (!effect.id.isEmpty())
            s.effects.append(effect);
    }
    return s;
}

void keepOverride(Settings &settings, int index, const QString &symbol, double value, double def) {
    if (index < 0 || index >= settings.effects.size() || symbol.isEmpty())
        return;
    if (!std::isfinite(value) || value == def)
        return;
    settings.effects[index].values.insert(symbol, float(value));
}

QString loadOverrides(Settings &settings, const std::function<QJsonObject(int)> &query) {
    for (int i = 0; i < settings.effects.size(); ++i) {
        if (!settings.effects[i].on)
            continue;
        const QJsonObject reply = query(i);
        if (!reply.value("ok").toBool())
            return reply.value("error").toString(QStringLiteral("could not read the effect controls"));
        for (const auto &v : reply.value("params").toArray()) {
            const QJsonObject p = v.toObject();
            keepOverride(settings, i, p.value("symbol").toString(), p.value("value").toDouble(), p.value("default").toDouble());
        }
    }
    return {};
}

Report file(const QString &inputPath, const QString &outputPath, const Settings &settings) {
    Report report;
    if (inputPath.trimmed().isEmpty() || outputPath.trimmed().isEmpty()) {
        report.error = QStringLiteral("missing the input or the output file");
        return report;
    }
    const QString input = QFileInfo(inputPath).absoluteFilePath();
    const QString output = QFileInfo(outputPath).absoluteFilePath();
    const QString inCanon = QFileInfo(input).canonicalFilePath();
    if (!inCanon.isEmpty() && inCanon == QFileInfo(output).canonicalFilePath()) {
        report.error = QStringLiteral("input and output are the same file");
        return report;
    }

    const OutFormat outFormat = formatFor(output);
    if (outFormat.format == 0) {
        report.error = QStringLiteral("unsupported output. Use .wav, .flac, .aiff, .ogg or .mp3");
        return report;
    }
    const QFileInfo outInfo(output);
    if (!outInfo.dir().exists()) {
        report.error = QStringLiteral("no such directory %1").arg(outInfo.absolutePath());
        return report;
    }

    SF_INFO inInfo{};
    Snd in;
    in.p = sf_open(QFile::encodeName(input).constData(), SFM_READ, &inInfo);
    if (!in.p) {
        report.error = QStringLiteral("could not open %1: %2").arg(input, sndError(nullptr));
        return report;
    }
    if (inInfo.samplerate <= 0 || inInfo.channels <= 0) {
        report.error = QStringLiteral("%1 has no audio").arg(input);
        return report;
    }
    if (inInfo.channels > 64) {
        report.error = QStringLiteral("%1 has %2 channels. Up to 64 are supported").arg(input).arg(inInfo.channels);
        return report;
    }
    report.sampleRate = inInfo.samplerate;
    report.channels = inInfo.channels;
    report.format = QString::fromLatin1(outFormat.name);

    SF_INFO check{};
    check.samplerate = inInfo.samplerate;
    check.channels = inInfo.channels;
    check.format = outFormat.format;
    if (!sf_format_check(&check)) {
        report.error = QStringLiteral("cannot store %1 as %2").arg(QFileInfo(input).fileName(), report.format);
        return report;
    }

    const int channels = inInfo.channels;
    const double rate = inInfo.samplerate;
    dsp::Processor processor;
    processor.post(dsp::makeParams(rate, settings.eq, settings.left, settings.right, eq::autoPreamp(settings.left, settings.right),
                                   settings.width / 100.0, settings.room, settings.balance));
    if (std::any_of(settings.effects.begin(), settings.effects.end(), [](const Effect &e) { return e.on; })) {
        auto chain = std::make_unique<dsp::Chain>();
        for (const Effect &effect : settings.effects) {
            if (!effect.on)
                continue;
            QString error;
            auto instance = plugins::Catalog::shared().instantiate(effect.id, rate, effect.values, &error);
            if (!instance) {
                report.error = QStringLiteral("%1: %2").arg(effect.id, error.isEmpty() ? QStringLiteral("could not start") : error);
                return report;
            }
            chain->instances.push_back(std::move(instance));
        }
        processor.post(std::move(chain));
    }

    QTemporaryFile temp(QDir::temp().filePath(QStringLiteral("preamp-export-XXXXXX.w64")));
    temp.setAutoRemove(true);
    if (!temp.open()) {
        report.error = QStringLiteral("could not create a temporary file");
        return report;
    }
    const QString tempPath = temp.fileName();
    temp.close();

    SF_INFO tempInfo{};
    tempInfo.samplerate = inInfo.samplerate;
    tempInfo.channels = channels;
    tempInfo.format = SF_FORMAT_W64 | SF_FORMAT_FLOAT;
    Snd raw;
    raw.p = sf_open(QFile::encodeName(tempPath).constData(), SFM_WRITE, &tempInfo);
    if (!raw.p) {
        report.error = QStringLiteral("could not create a temporary file: %1").arg(sndError(nullptr));
        return report;
    }

    const uint32_t block = BlockFrames;
    std::vector<float> inL(block), inR(block), outL(block), outR(block);
    std::vector<float> interleaved(size_t(block) * channels), processed(size_t(block) * channels);

    // One silent block finishes the gain ramp. The file then starts where
    // live listening already is.
    {
        const float *src[2] = {inL.data(), inR.data()};
        float *dst[2] = {outL.data(), outR.data()};
        processor.process(src, dst, block);
    }

    for (;;) {
        const sf_count_t got = sf_readf_float(in.p, interleaved.data(), block);
        if (got <= 0) {
            if (sf_error(in.p) != SF_ERR_NO_ERROR) {
                report.error = QStringLiteral("could not read %1: %2").arg(input, sndError(in.p));
                report.frames = 0;
                return report;
            }
            break;
        }
        for (sf_count_t i = 0; i < got; ++i) {
            const float *frame = interleaved.data() + i * channels;
            if (channels == 1)
                inL[size_t(i)] = inR[size_t(i)] = frame[0];
            else {
                inL[size_t(i)] = frame[0];
                inR[size_t(i)] = frame[1];
            }
        }
        const float *src[2] = {inL.data(), inR.data()};
        float *dst[2] = {outL.data(), outR.data()};
        processor.process(src, dst, uint32_t(got));
        for (sf_count_t i = 0; i < got; ++i) {
            float *frame = processed.data() + i * channels;
            const float *srcFrame = interleaved.data() + i * channels;
            if (channels == 1)
                frame[0] = 0.5f * (outL[size_t(i)] + outR[size_t(i)]);
            else {
                frame[0] = outL[size_t(i)];
                frame[1] = outR[size_t(i)];
                for (int c = 2; c < channels; ++c)
                    frame[c] = srcFrame[c];
            }
            for (int c = 0; c < channels; ++c)
                if (std::isfinite(frame[c]))
                    report.peak = std::max(report.peak, std::abs(double(frame[c])));
        }
        if (sf_writef_float(raw.p, processed.data(), got) != got) {
            report.error = QStringLiteral("could not store the render: %1").arg(sndError(raw.p));
            report.frames = 0;
            return report;
        }
        report.frames += got;
    }
    if (raw.close() != 0) {
        report.error = QStringLiteral("could not store the render");
        report.frames = 0;
        return report;
    }
    in.close();

    // 16-bit full scale is 32767/32768. A sample of 1.0 does not fit, so an
    // integer or lossy file is turned down until its peak does. Float files
    // keep the overs: that is the chain, with nothing clipped.
    double scale = 1;
    if (!storesOvers(outFormat.format)) {
        const double limit = 32767.0 / 32768.0;
        if (report.peak > limit)
            scale = limit / report.peak;
    }
    if (scale < 1)
        report.headroomDb = -20.0 * std::log10(scale);

    const QString partial = outInfo.absolutePath() + "/." + outInfo.fileName() + ".preamp-partial";
    QFile::remove(partial);
    SF_INFO outInfoHeader{};
    outInfoHeader.samplerate = inInfo.samplerate;
    outInfoHeader.channels = channels;
    outInfoHeader.format = outFormat.format;
    Snd out;
    out.p = sf_open(QFile::encodeName(partial).constData(), SFM_WRITE, &outInfoHeader);
    if (!out.p) {
        report.error = QStringLiteral("could not write %1: %2").arg(output, sndError(nullptr));
        report.frames = 0;
        return report;
    }
    sf_command(out.p, SFC_SET_CLIPPING, nullptr, SF_TRUE);

    SF_INFO readInfo{};
    Snd rendered;
    rendered.p = sf_open(QFile::encodeName(tempPath).constData(), SFM_READ, &readInfo);
    if (!rendered.p) {
        report.error = QStringLiteral("could not store the render: %1").arg(sndError(nullptr));
        report.frames = 0;
        out.close();
        QFile::remove(partial);
        return report;
    }
    std::vector<float> chunk(size_t(block) * channels);
    for (;;) {
        const sf_count_t got = sf_readf_float(rendered.p, chunk.data(), block);
        if (got <= 0) {
            if (sf_error(rendered.p) != SF_ERR_NO_ERROR) {
                report.error = QStringLiteral("could not store the render: %1").arg(sndError(rendered.p));
                report.frames = 0;
                out.close();
                QFile::remove(partial);
                return report;
            }
            break;
        }
        if (scale != 1) {
            for (sf_count_t i = 0; i < got * channels; ++i)
                chunk[size_t(i)] = float(double(chunk[size_t(i)]) * scale);
        }
        if (sf_writef_float(out.p, chunk.data(), got) != got) {
            report.error = QStringLiteral("could not write %1: %2").arg(output, sndError(out.p));
            report.frames = 0;
            out.close();
            QFile::remove(partial);
            return report;
        }
    }
    rendered.close();
    if (out.close() != 0) {
        report.error = QStringLiteral("could not write %1").arg(output);
        report.frames = 0;
        QFile::remove(partial);
        return report;
    }
    QString error;
    if (!commitFile(partial, output, &error)) {
        report.error = error;
        report.frames = 0;
        QFile::remove(partial);
        return report;
    }
    report.ok = true;
    return report;
}

} // namespace render
