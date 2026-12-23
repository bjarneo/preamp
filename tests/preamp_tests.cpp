#include <QDir>
#include <QFile>
#include <QJsonArray>
#include <QJsonObject>
#include <QPainter>
#include <QTemporaryDir>
#include <QtTest>
#include <cfloat>
#include <cmath>
#include <sndfile.h>
#include <vector>

#include "analyzer.h"
#include "autoeq.h"
#include "brand.h"
#include "dsp.h"
#include "eq.h"
#include "graph.h"
#include "plugins.h"
#include "render.h"
#include "theme.h"
#include "translator.h"

namespace {

void write(const QString &path, const QByteArray &contents) {
    QFile file(path);
    QVERIFY(file.open(QIODevice::WriteOnly));
    file.write(contents);
}

std::vector<float> sine(double freq, double amplitude, int frames, double rate = 48000) {
    std::vector<float> out(frames);
    for (int i = 0; i < frames; ++i)
        out[i] = float(amplitude * std::sin(2 * M_PI * freq * i / rate));
    return out;
}

// Runs a mono signal through the processor on both channels, in quanta.
std::vector<float> run(dsp::Processor &p, const std::vector<float> &in, uint32_t quantum = 1024) {
    std::vector<float> outL(in.size()), outR(in.size());
    for (size_t at = 0; at < in.size(); at += quantum) {
        const uint32_t n = uint32_t(std::min<size_t>(quantum, in.size() - at));
        const float *src[2] = {in.data() + at, in.data() + at};
        float *dst[2] = {outL.data() + at, outR.data() + at};
        p.process(src, dst, n);
    }
    return outL;
}

double peakOf(const std::vector<float> &v, size_t from) {
    double peak = 0;
    for (size_t i = from; i < v.size(); ++i)
        peak = std::max(peak, double(std::abs(v[i])));
    return peak;
}

bool writeWav(const QString &path, const std::vector<float> &interleaved, int channels, int rate) {
    SF_INFO info{};
    info.samplerate = rate;
    info.channels = channels;
    info.format = SF_FORMAT_WAV | SF_FORMAT_FLOAT;
    SNDFILE *file = sf_open(QFile::encodeName(path).constData(), SFM_WRITE, &info);
    if (!file)
        return false;
    const sf_count_t frames = sf_count_t(interleaved.size() / channels);
    const bool ok = sf_writef_float(file, interleaved.data(), frames) == frames && sf_close(file) == 0;
    return ok;
}

struct Wav {
    std::vector<float> samples;
    int rate = 0;
    int channels = 0;
    bool ok = false;
};

Wav readWav(const QString &path) {
    Wav wav;
    SF_INFO info{};
    SNDFILE *file = sf_open(QFile::encodeName(path).constData(), SFM_READ, &info);
    if (!file)
        return wav;
    wav.rate = info.samplerate;
    wav.channels = info.channels;
    wav.samples.resize(size_t(info.frames) * info.channels);
    const sf_count_t got = sf_readf_float(file, wav.samples.data(), info.frames);
    wav.ok = sf_close(file) == 0 && got == info.frames;
    return wav;
}

// The same prime and block size as render::file, so a mismatch here is a
// drift between the file and the live processor.
std::vector<float> throughProcessor(const std::vector<float> &interleaved, int channels, int rate, const render::Settings &settings) {
    dsp::Processor processor;
    processor.post(dsp::makeParams(rate, settings.eq, settings.left, settings.right, eq::autoPreamp(settings.left, settings.right),
                                   settings.width / 100.0, settings.room, settings.balance));
    const uint32_t block = render::BlockFrames;
    std::vector<float> inL(block), inR(block), outL(block), outR(block);
    const float *silent[2] = {inL.data(), inR.data()};
    float *primed[2] = {outL.data(), outR.data()};
    processor.process(silent, primed, block);

    std::vector<float> out(interleaved.size());
    const int frames = int(interleaved.size() / channels);
    for (int at = 0; at < frames;) {
        const uint32_t count = uint32_t(std::min(int(block), frames - at));
        for (uint32_t i = 0; i < count; ++i) {
            if (channels == 1)
                inL[i] = inR[i] = interleaved[at + i];
            else {
                inL[i] = interleaved[(at + i) * channels];
                inR[i] = interleaved[(at + i) * channels + 1];
            }
        }
        const float *src[2] = {inL.data(), inR.data()};
        float *dst[2] = {outL.data(), outR.data()};
        processor.process(src, dst, count);
        for (uint32_t i = 0; i < count; ++i) {
            if (channels == 1)
                out[at + i] = 0.5f * (outL[i] + outR[i]);
            else {
                out[(at + i) * channels] = outL[i];
                out[(at + i) * channels + 1] = outR[i];
                for (int c = 2; c < channels; ++c)
                    out[(at + i) * channels + c] = interleaved[(at + i) * channels + c];
            }
        }
        at += int(count);
    }
    return out;
}

QString sampleMismatch(const std::vector<float> &got, const std::vector<float> &want) {
    if (got.size() != want.size())
        return QStringLiteral("length %1 vs %2").arg(got.size()).arg(want.size());
    for (size_t i = 0; i < got.size(); ++i)
        if (got[i] != want[i])
            return QStringLiteral("sample %1: got %2 want %3").arg(i).arg(got[i]).arg(want[i]);
    return {};
}

double channelRms(const std::vector<float> &interleaved, int channels, int channel, size_t fromFrame) {
    double sum = 0;
    int n = 0;
    const size_t frames = interleaved.size() / size_t(channels);
    for (size_t i = fromFrame; i < frames; ++i) {
        const double v = interleaved[i * channels + channel];
        sum += v * v;
        ++n;
    }
    return n ? std::sqrt(sum / n) : 0;
}

std::vector<float> stereoTone(double freq, double left, double right, int frames, int rate) {
    std::vector<float> out(size_t(frames) * 2);
    for (int i = 0; i < frames; ++i) {
        const double w = 2 * M_PI * freq * i / rate;
        out[size_t(i) * 2] = float(left * std::sin(w));
        out[size_t(i) * 2 + 1] = float(right * std::sin(w + (left == right ? 0 : 0.4)));
    }
    return out;
}

render::Settings chain(eq::Bands bands) {
    render::Settings s;
    s.left = s.right = bands;
    return s;
}

} // namespace

class PreampTests : public QObject {
    Q_OBJECT

private slots:
    void flatIsFlat() {
        const eq::Bands flat = eq::flat();
        QCOMPARE(flat.size(), eq::BandCount);
        for (double f : {20.0, 100.0, 1000.0, 10000.0, 20000.0})
            QVERIFY(std::abs(eq::response(flat, f)) < 1e-9);
        QCOMPARE(eq::autoPreamp(flat, flat), 0.0);
    }

    void peakReachesItsGainAtItsCentre() {
        eq::Band b{1000, 6, 1.41, eq::FilterType::Peak};
        QVERIFY(std::abs(eq::response(b, 1000) - 6) < 0.05);
        QVERIFY(std::abs(eq::response(b, 20)) < 0.1);
    }

    void shelvesReachTheirGainAtTheEdges() {
        eq::Band low{100, -8, 0.71, eq::FilterType::LowShelf};
        eq::Band high{8000, 5, 0.71, eq::FilterType::HighShelf};
        QVERIFY(std::abs(eq::response(low, 20) + 8) < 0.3);
        QVERIFY(std::abs(eq::response(high, 20000) - 5) < 0.4);
    }

    void preampCutsTheLoudestPointToHalfDecibels() {
        eq::Bands boost = eq::fromGains({6, 5, 3.5, 1.5, 0, 0, 0, 0, 0, 0});
        const double cut = eq::autoPreamp(boost, boost);
        QVERIFY(cut < 0);
        QCOMPARE(std::fmod(cut * 2, 1.0), 0.0);
        double loudest = 0;
        for (int i = 0; i <= 400; ++i)
            loudest = std::max(loudest, eq::response(boost, std::pow(10, std::log10(20) + i / 400.0 * 3)));
        QVERIFY(loudest + cut <= 0.001);
        QVERIFY(loudest + cut > -0.5);
    }

    void macrosMoveTheirBands() {
        const eq::Bands bass = eq::withMacro(eq::flat(), 0, 4);
        QVERIFY(std::abs(eq::macro(bass, 0) - 4) < 0.1);
        QCOMPARE(bass[9].gain, 0.0);
        QVERIFY(bass[0].gain > bass[2].gain);
    }

    void normalizedKeepsLimits() {
        eq::Bands b = eq::flat();
        b[0].gain = 40;
        b[1].freq = 5;
        b[2].q = 100;
        b = eq::normalized(b);
        QCOMPARE(b[0].gain, eq::MaxGain);
        QCOMPARE(b[1].freq, eq::MinFreq);
        QCOMPARE(b[2].q, eq::MaxQ);
        QCOMPARE(eq::normalized({}).size(), eq::BandCount);
    }

    void bandsSurviveJson() {
        const eq::Bands b = eq::fromGains({1, -2, 3, 0, 0, 0, 0, 0, 0, 4});
        QCOMPARE(eq::fromJson(eq::toJson(b)), b);
    }

    void parsesAutoEqProfiles() {
        const QString text = "Preamp: -6.1 dB\n"
                             "Filter 1: ON LSC Fc 105 Hz Gain 6.4 dB Q 0.70\n"
                             "Filter 2: ON PK Fc 8800 Hz Gain 5.1 dB Q 1.42\n"
                             "Filter 3: ON PK Fc 37 Hz Gain 0.7 dB Q 3.96\n"
                             "Filter 4: ON HSC Fc 10000 Hz Gain -2.1 dB Q 0.70\n";
        const eq::Bands b = eq::parseAutoEq(text);
        QCOMPARE(b.size(), eq::BandCount);
        for (int i = 1; i < b.size(); ++i)
            QVERIFY(b[i - 1].freq <= b[i].freq);
        // The four filters stay as given; six flat bands fill the gaps.
        int flat = 0;
        bool shelf = false, high = false;
        for (const eq::Band &band : b) {
            flat += band.gain == 0 && band.type == eq::FilterType::Peak;
            shelf |= band.type == eq::FilterType::LowShelf && band.freq == 105 && band.gain == 6.4;
            high |= band.type == eq::FilterType::HighShelf && band.freq == 10000 && band.gain == -2.1;
        }
        QCOMPARE(flat, 6);
        QVERIFY(shelf);
        QVERIFY(high);
        QVERIFY(eq::parseAutoEq("nothing here").isEmpty());
    }

    void readsTheAutoEqIndex() {
        const QString md = "# Index\n"
                           "- [Sennheiser HD 650](./oratory1990/over-ear/Sennheiser%20HD%20650) by oratory1990\n"
                           "- [Sennheiser HD 650](./crinacle/GRAS%2043AG-7%20over-ear/Sennheiser%20HD%20650) by crinacle\n"
                           "- [Bad](./../../etc/passwd) by nobody\n";
        const auto entries = AutoEq::parseIndex(md);
        QCOMPARE(entries.size(), 2);
        QCOMPARE(entries[0].path, QString("oratory1990/over-ear/Sennheiser HD 650"));
        QCOMPARE(entries[0].source, QString("oratory1990"));
    }

    void namesAutoEqPresets() {
        QCOMPARE(AutoEq::presetName("Sennheiser HD 650"), QString::fromUtf8("HD 650 · AutoEQ"));
        QCOMPARE(AutoEq::presetName("Apple AirPods Pro 2"), QString::fromUtf8("AirPods Pro 2 · AutoEQ"));
        QCOMPARE(AutoEq::presetName("Unknownbrand X1"), QString::fromUtf8("Unknownbrand X1 · AutoEQ"));
    }

    void processorPassesAudioThrough() {
        dsp::Processor p;
        const eq::Bands flat = eq::flat();
        p.post(dsp::makeParams(48000, true, flat, flat, 0, 1, dsp::Room::Off, 0));
        const auto in = sine(440, 0.5, 48000);
        const auto out = run(p, in);
        for (size_t i = 0; i < in.size(); ++i)
            QVERIFY(std::abs(out[i] - in[i]) < 1e-5);
    }

    void processorAppliesBandsAndPreamp() {
        dsp::Processor p;
        eq::Bands b = eq::flat();
        b[5].gain = 6; // 1 kHz
        const double preamp = eq::autoPreamp(b, b);
        p.post(dsp::makeParams(48000, true, b, b, preamp, 1, dsp::Room::Off, 0));
        const auto out = run(p, sine(1000, 0.25, 48000));
        // +6 dB at the centre, then the preamp's cut: close to unity.
        const double gainDb = 20 * std::log10(peakOf(out, 24000) / 0.25);
        QVERIFY2(std::abs(gainDb - (6 + preamp)) < 0.3, qPrintable(QString::number(gainDb)));
    }

    void bypassSkipsTheEqualizer() {
        dsp::Processor p;
        eq::Bands b = eq::flat();
        b[5].gain = 12;
        p.post(dsp::makeParams(48000, false, b, b, -12, 1, dsp::Room::Off, 0));
        const auto out = run(p, sine(1000, 0.25, 24000));
        QVERIFY(std::abs(peakOf(out, 12000) - 0.25) < 0.001);
    }

    void balanceTurnsOneSideDown() {
        dsp::Processor p;
        const eq::Bands flat = eq::flat();
        p.post(dsp::makeParams(48000, true, flat, flat, 0, 1, dsp::Room::Off, 50));
        // The gain ramps across the first block, so measure after it.
        const auto in = sine(440, 0.5, 9600);
        std::vector<float> outL(in.size()), outR(in.size());
        for (size_t at = 0; at < in.size(); at += 1024) {
            const uint32_t n = uint32_t(std::min<size_t>(1024, in.size() - at));
            const float *src[2] = {in.data() + at, in.data() + at};
            float *dst[2] = {outL.data() + at, outR.data() + at};
            p.process(src, dst, n);
        }
        QVERIFY(std::abs(peakOf(outL, 4800) - 0.25) < 0.01);
        QVERIFY(std::abs(peakOf(outR, 4800) - 0.5) < 0.01);
    }

    void effectControlsStayInTheirRange() {
        plugins::Param ratio;
        ratio.min = 1;
        ratio.max = 100;
        ratio.def = 4;
        QCOMPARE(plugins::clamp(ratio, 500), 100.f);
        QCOMPARE(plugins::clamp(ratio, 0), 1.f);
        QCOMPARE(plugins::clamp(ratio, 2.5f), 2.5f);
        QCOMPARE(plugins::clamp(ratio, NAN), 4.f);

        plugins::Param mode = ratio;
        mode.integer = true;
        QCOMPARE(plugins::clamp(mode, 2.6f), 3.f);

        // LADSPA and LV2 take a switch as on above 0.
        plugins::Param toggle;
        toggle.toggled = true;
        QCOMPARE(plugins::clamp(toggle, 0.7f), 1.f);
        QCOMPARE(plugins::clamp(toggle, 0.2f), 1.f);
        QCOMPARE(plugins::clamp(toggle, 0.f), 0.f);
        QCOMPARE(plugins::clamp(toggle, -1.f), 0.f);

        plugins::Param open;
        open.min = -FLT_MAX;
        open.max = FLT_MAX;
        QCOMPARE(plugins::clamp(open, -1e6f), -1e6f);

        // A plugin can give its bounds in the wrong order.
        plugins::Param reversed;
        reversed.min = 10;
        reversed.max = 0;
        QCOMPARE(plugins::clamp(reversed, 20), 10.f);
        QCOMPARE(plugins::clamp(reversed, -5), 0.f);
    }

    void effectControlsKnowTheirNamedValues() {
        const QString id = QStringLiteral("lv2:http://lsp-plug.in/plugins/lv2/limiter_stereo");
        if (!plugins::Catalog::shared().find(id, nullptr))
            QSKIP("lsp-plugins-lv2 is not installed");
        const QVector<plugins::Param> params = plugins::Catalog::shared().params(id, 48000);
        auto named = [&](const char *symbol) {
            return std::find_if(params.begin(), params.end(), [&](const plugins::Param &p) { return p.symbol == symbol; });
        };
        const auto mode = named("mode");
        QVERIFY(mode != params.end());
        QVERIFY(mode->enumeration);
        QCOMPARE(mode->options.size(), 12);
        const auto threshold = named("th");
        QVERIFY(threshold != params.end());
        QVERIFY(!threshold->enumeration);
        QVERIFY(threshold->min < threshold->max);
    }

    void effectControlChangesTheSoundWhileItPlays() {
        const QString id = QStringLiteral("lv2:http://lsp-plug.in/plugins/lv2/compressor_stereo");
        if (!plugins::Catalog::shared().find(id, nullptr))
            QSKIP("lsp-plugins-lv2 is not installed");
        const QVector<plugins::Param> params = plugins::Catalog::shared().params(id, 48000);
        const auto gain = std::find_if(params.begin(), params.end(), [](const plugins::Param &p) { return p.symbol == "g_out"; });
        QVERIFY(gain != params.end());
        QCOMPARE(gain->def, 1.f);

        QString error;
        auto instance = plugins::Catalog::shared().instantiate(id, 48000, {}, &error);
        QVERIFY2(instance, qPrintable(error));
        // Far below the threshold, so the compressor only applies its gains.
        const auto in = sine(1000, 0.02, 48000);
        auto play = [&] {
            std::vector<float> l(in.size()), r(in.size());
            for (size_t at = 0; at < in.size(); at += 1024) {
                const uint32_t n = uint32_t(std::min<size_t>(1024, in.size() - at));
                const float *src[2] = {in.data() + at, in.data() + at};
                float *dst[2] = {l.data() + at, r.data() + at};
                instance->run(src, dst, n);
            }
            return peakOf(l, 24000);
        };
        const double before = play();
        instance->set(gain->port, 0.5f);
        const double after = play();
        QVERIFY2(std::abs(after / before - 0.5) < 0.02, qPrintable(QString("%1 -> %2").arg(before).arg(after)));
    }

    void analyzerFindsATone() {
        Analyzer a;
        const auto s = sine(1000, 0.5, Analyzer::Size);
        const QVector<float> levels = a.levels(s.data(), 48000);
        QCOMPARE(levels.size(), Analyzer::Bands);
        const int loudest = int(std::max_element(levels.begin(), levels.end()) - levels.begin());
        const double centre = 20 * std::pow(1000.0, (loudest + .5) / Analyzer::Bands);
        QVERIFY2(std::abs(std::log2(centre / 1000)) < 0.2, qPrintable(QString::number(centre)));
        QVERIFY(levels[loudest] > -8 && levels[loudest] < -4);
    }

    void themeFallsBackToTokyoNight() {
        QTemporaryDir dir;
        Theme theme(dir.path());
        QCOMPARE(theme.bg(), QColor("#1a1b26"));
        QCOMPARE(theme.ac(), QColor("#7aa2f7"));
    }

    void themeDerivesTokens() {
        QTemporaryDir dir;
        QDir(dir.path()).mkpath("theme");
        write(dir.path() + "/theme/colors.toml",
              "accent = \"#112233\"\nbackground = \"#000000\"\nforeground = \"#ffffff\"\n"
              "dark_background = \"#010101\"\nselection = \"#202020\"\ndark_foreground = \"#808080\"\ncyan = \"#00ffff\"\n");
        Theme theme(dir.path());
        QCOMPARE(theme.ac(), QColor("#112233"));
        QCOMPARE(theme.bd(), QColor("#010101"));
        QCOMPARE(theme.hl(), QColor("#202020"));
        QCOMPARE(theme.mu(), QColor("#808080"));
        QCOMPARE(theme.a2(), QColor("#00ffff"));
        // Lines sit a quarter of the way from a selected row to quiet text.
        QCOMPARE(theme.ln(), Theme::mix(QColor("#202020"), QColor("#808080"), .25));
    }

    void themeKeepsQuietTextReadable() {
        QTemporaryDir dir;
        QDir(dir.path()).mkpath("theme");
        write(dir.path() + "/theme/colors.toml",
              "background = \"#101010\"\nforeground = \"#f0f0f0\"\ndark_foreground = \"#141414\"\n");
        Theme theme(dir.path());
        QVERIFY(theme.mu() != QColor("#141414"));
    }

    void themeFollowsHyprlandRounding() {
        QTemporaryDir dir;
        const QString response = dir.filePath("response.json"), command = dir.filePath("hyprctl");
        write(command, "#!/bin/sh\ncat '" + response.toUtf8() + "'\n");
        QVERIFY(QFile::setPermissions(command, QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner));
        write(response, "{\"int\":0}");
        Theme theme(dir.path(), nullptr, command);
        QCOMPARE(theme.radius(), 0);
        write(response, "{\"int\":6}");
        QTRY_COMPARE_WITH_TIMEOUT(theme.radius(), 6, 5000);
    }

    void translatorFallsBackToEnglish() {
        QTemporaryDir dir;
        Translator translator(dir.path() + "/language", dir.path());
        QCOMPARE(translator.language(), QString("en"));
        QVERIFY(translator.translate("Main", "presets").isNull());
    }

    void translatorFollowsTheLanguageFile() {
        QTemporaryDir dir;
        write(dir.path() + "/language", "pt-BR\n");
        write(dir.path() + "/pt.json", R"({"presets": "predefinições", "bypass": "ignorar"})");
        write(dir.path() + "/pt-BR.json", R"({"presets": "predefinições BR"})");
        Translator translator(dir.path() + "/language", dir.path());
        QCOMPARE(translator.translate("Main", "presets"), QString::fromUtf8("predefinições BR"));
        QCOMPARE(translator.translate("Main", "bypass"), QString("ignorar"));
    }

    void translatorPicksPluralForms() {
        QTemporaryDir dir;
        write(dir.path() + "/language", "ru\n");
        write(dir.path() + "/en.json", R"({"%n streams": {"one": "%n stream", "other": "%n streams"}})");
        write(dir.path() + "/ru.json", R"({"%n streams": {"one": "%n поток", "few": "%n потока", "many": "%n потоков", "other": "%n потока"}})");
        Translator translator(dir.path() + "/language", dir.path());
        QCOMPARE(translator.translate("Main", "%n streams", nullptr, 21), QString::fromUtf8("%n поток"));
        QCOMPARE(translator.translate("Main", "%n streams", nullptr, 25), QString::fromUtf8("%n потоков"));
    }

    void shippedCatalogsParse() {
        // Every catalog compiled into the app must be valid and keep its
        // placeholders, or a language switch shows broken text.
        const QString root = QStringLiteral(PREAMP_SOURCE_DIR);
        for (const QString &dirName : {QStringLiteral("/src/i18n"), QStringLiteral("/src/shell/i18n")}) {
            QDir dir(root + dirName);
            for (const QString &name : dir.entryList({"*.json"})) {
                QFile file(dir.filePath(name));
                QVERIFY(file.open(QIODevice::ReadOnly));
                QJsonParseError error;
                const QJsonDocument doc = QJsonDocument::fromJson(file.readAll(), &error);
                QVERIFY2(error.error == QJsonParseError::NoError, qPrintable(name + ": " + error.errorString()));
                const QJsonObject o = doc.object();
                for (auto it = o.begin(); it != o.end(); ++it) {
                    if (!it.value().isString())
                        continue;
                    for (const QString &ph : {QStringLiteral("%1"), QStringLiteral("%2")})
                        if (it.key().contains(ph))
                            QVERIFY2(it.value().toString().contains(ph), qPrintable(name + ": " + it.key()));
                }
            }
        }
    }

    void everyWindowStringIsTranslated() {
        // A string missing from a catalog stays in English after a language
        // switch, so every catalog must list every string the window shows.
        const QString root = QStringLiteral(PREAMP_SOURCE_DIR);
        // An ordinary string, as moc stops reading at a raw string with quotes.
        static const QRegularExpression call(QStringLiteral("qsTr\\(\"((?:[^\"\\\\]|\\\\.)*)\""));
        QSet<QString> strings;
        QDir qml(root + "/src/qml");
        for (const QString &name : qml.entryList({"*.qml"})) {
            QFile file(qml.filePath(name));
            QVERIFY(file.open(QIODevice::ReadOnly));
            const QString text = QString::fromUtf8(file.readAll());
            for (auto it = call.globalMatch(text); it.hasNext();)
                strings.insert(it.next().captured(1).replace("\\\"", "\""));
        }
        QVERIFY(strings.size() > 50);
        QDir dir(root + "/src/i18n");
        for (const QString &name : dir.entryList({"*.json"})) {
            if (name == "en.json")
                continue;
            QFile file(dir.filePath(name));
            QVERIFY(file.open(QIODevice::ReadOnly));
            const QJsonObject o = QJsonDocument::fromJson(file.readAll()).object();
            QStringList missing;
            for (const QString &s : std::as_const(strings))
                if (!o.contains(s))
                    missing << s;
            missing.sort();
            QVERIFY2(missing.isEmpty(), qPrintable(name + " lacks: " + missing.join(" | ")));
        }
    }

    void everySocketCommandHasACliCommand() {
        // Scripts and agents can do all that the window and the bar widget
        // can, so a new socket command needs a command line that sends it.
        const QString root = QStringLiteral(PREAMP_SOURCE_DIR);
        auto read = [&](const QString &path) {
            QFile file(root + path);
            return file.open(QIODevice::ReadOnly) ? QString::fromUtf8(file.readAll()) : QString();
        };
        const QString daemon = read("/src/daemon.cpp");
        const QString cli = read("/src/cli.cpp");
        static const QRegularExpression handled(QStringLiteral("cmd == \"([A-Za-z]+)\""));
        QSet<QString> commands;
        for (auto it = handled.globalMatch(daemon); it.hasNext();)
            commands.insert(it.next().captured(1));
        QVERIFY(commands.size() > 30);
        QStringList missing;
        for (const QString &c : std::as_const(commands))
            if (!cli.contains('"' + c + '"'))
                missing << c;
        missing.sort();
        QVERIFY2(missing.isEmpty(), qPrintable("no command line sends: " + missing.join(", ")));
    }

    void barWidgetLoadsOnOmarchy40() {
        // Omarchy 4.0.6 has no Commons.Translations, no Commons.I18n and no
        // lazy content in KeyboardPanel. A widget that uses one of them does
        // not load there at all.
        const QDir dir(QStringLiteral(PREAMP_SOURCE_DIR "/src/shell"));
        static const QRegularExpression comment(QStringLiteral("//[^\n]*"));
        static const QRegularExpression newer(QStringLiteral("Commons\\.(Translations|I18n)|^\\s*content:|loadedContent|ensureContent\\("),
                                              QRegularExpression::MultilineOption);
        QStringList found;
        for (const QString &name : dir.entryList({"*.qml", "*.js"})) {
            QFile file(dir.filePath(name));
            QVERIFY(file.open(QIODevice::ReadOnly));
            const QString source = QString::fromUtf8(file.readAll()).remove(comment);
            if (const QRegularExpressionMatch m = newer.match(source); m.hasMatch())
                found << name + ": " + m.captured(0).trimmed();
        }
        QVERIFY(dir.entryList({"*.qml"}).size() > 5);
        QVERIFY2(found.isEmpty(), qPrintable("needs Omarchy 4.5: " + found.join(", ")));
    }

    void miniCurveShowsThePresetShape() {
        // The preset card's thumbnail: Bass boost sits well above the zero
        // line at the low end and on it at the high end.
        GraphItem graph;
        graph.setSize(QSizeF(200, 60));
        graph.setLook("mini");
        graph.setProperty("accent", QColor(Qt::white));
        QVariantList bands;
        for (const eq::Band &b : eq::builtins().at(1).left)
            bands << QVariantMap{{"f", b.freq}, {"g", b.gain}, {"q", b.q}, {"t", eq::typeName(b.type)}};
        graph.setBands(bands);

        QImage image(200, 60, QImage::Format_ARGB32_Premultiplied);
        image.fill(Qt::black);
        QPainter painter(&image);
        graph.paint(&painter);
        painter.end();

        // The brightest pixel in a column is the curve's stroke.
        auto strokeRow = [&](int x) {
            int row = -1, brightest = 0;
            for (int y = 0; y < image.height(); ++y)
                if (const int v = qGray(image.pixel(x, y)); v > brightest) {
                    brightest = v;
                    row = y;
                }
            return row;
        };
        QVERIFY2(strokeRow(4) < 18, qPrintable(QString::number(strokeRow(4))));
        QVERIFY2(std::abs(strokeRow(195) - 30) <= 1, qPrintable(QString::number(strokeRow(195))));
    }

    void iconFollowsThePalette() {
        const QString svg = brand::iconSvg(QColor("#16161e"), QColor("#3b4261"), QColor("#7aa2f7"), false);
        QVERIFY(svg.contains("fill=\"#7aa2f7\""));
        QVERIFY(svg.contains("x=\"16\" y=\"57\" width=\"28\" height=\"25\""));
        QVERIFY(svg.contains("x=\"56\" y=\"18\" width=\"28\" height=\"64\""));
        QVERIFY(!svg.contains("rx="));
        QVERIFY(brand::iconSvg(Qt::black, Qt::gray, Qt::white, true).contains("rx=\"22\""));
    }

    void exportSettingsFollowTheDaemonState() {
        eq::Bands bands = eq::flat();
        bands[5].gain = 3;
        const QJsonObject state{{"bypass", true},
                                {"link", false},
                                {"width", 80},
                                {"balance", -15},
                                {"room", "hall"},
                                {"bands", QJsonObject{{"L", eq::toJson(bands)}, {"R", eq::toJson(eq::flat())}}},
                                {"plugins", QJsonArray{QJsonObject{{"id", "lv2:http://example.invalid/eq"}, {"on", true}},
                                                       QJsonObject{{"id", "lv2:http://example.invalid/off"}, {"on", false}}}}};
        render::Settings settings = render::fromState(state);
        QCOMPARE(settings.eq, false);
        QCOMPARE(settings.width, 80.0);
        QCOMPARE(settings.balance, -15.0);
        QCOMPARE(settings.room, dsp::Room::Hall);
        QCOMPARE(settings.left[5].gain, 3.0);
        QCOMPARE(settings.right[5].gain, 0.0);
        QCOMPARE(settings.effects.size(), 2);

        const QString error = render::loadOverrides(settings, [](int index) {
            if (index != 0)
                return QJsonObject{{"ok", false}, {"error", "asked for an effect that is off"}};
            return QJsonObject{{"ok", true},
                               {"params", QJsonArray{QJsonObject{{"symbol", "gain"}, {"value", 2.5}, {"default", 1.0}},
                                                     QJsonObject{{"symbol", "mix"}, {"value", 1.0}, {"default", 1.0}}}}};
        });
        QVERIFY(error.isEmpty());
        QCOMPARE(settings.effects[0].values.value("gain"), 2.5f);
        QVERIFY(!settings.effects[0].values.contains("mix"));
    }

    void offlineFlatIsTheInput() {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const int rate = 48000;
        const auto tone = stereoTone(440, 0.5, 0.25, 1500, rate);
        const QString in = dir.filePath("in.wav");
        const QString out = dir.filePath("out.wav");
        QVERIFY(writeWav(in, tone, 2, rate));
        const render::Report report = render::file(in, out, chain(eq::flat()));
        QVERIFY2(report.ok, qPrintable(report.error));
        QCOMPARE(report.sampleRate, rate);
        QCOMPARE(report.channels, 2);
        QCOMPARE(report.frames, qint64(1500));
        QCOMPARE(report.headroomDb, 0.0);
        QCOMPARE(report.format, QString("wav"));
        const Wav wav = readWav(out);
        QVERIFY(wav.ok);
        QVERIFY2(sampleMismatch(wav.samples, tone).isEmpty(), qPrintable(sampleMismatch(wav.samples, tone)));

        std::vector<float> mono(1500);
        for (int i = 0; i < 1500; ++i)
            mono[size_t(i)] = float(0.4 * std::sin(2 * M_PI * 220 * i / rate));
        const QString monoIn = dir.filePath("mono.wav");
        const QString monoOut = dir.filePath("mono-out.wav");
        QVERIFY(writeWav(monoIn, mono, 1, 44100));
        const render::Report monoReport = render::file(monoIn, monoOut, chain(eq::flat()));
        QVERIFY2(monoReport.ok, qPrintable(monoReport.error));
        QCOMPARE(monoReport.sampleRate, 44100);
        QCOMPARE(monoReport.channels, 1);
        const Wav back = readWav(monoOut);
        QVERIFY(back.ok);
        QCOMPARE(back.rate, 44100);
        QCOMPARE(back.channels, 1);
        QVERIFY2(sampleMismatch(back.samples, mono).isEmpty(), qPrintable(sampleMismatch(back.samples, mono)));
    }

    void offlineMatchesTheLiveProcessor() {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        eq::Bands bands = eq::flat();
        bands[5].gain = 9;
        bands[5].q = 1.41;
        const render::Settings settings = chain(bands);
        const int rate = 48000;
        const auto tone = stereoTone(1000, 0.2, -0.15, 3000, rate);
        const QString in = dir.filePath("in.wav");
        const QString out = dir.filePath("out.wav");
        QVERIFY(writeWav(in, tone, 2, rate));
        const render::Report report = render::file(in, out, settings);
        QVERIFY2(report.ok, qPrintable(report.error));
        const Wav wav = readWav(out);
        QVERIFY(wav.ok);
        const QString drift = sampleMismatch(wav.samples, throughProcessor(tone, 2, rate, settings));
        QVERIFY2(drift.isEmpty(), qPrintable(drift));

        const render::Report again = render::file(in, dir.filePath("again.wav"), settings);
        QVERIFY2(again.ok, qPrintable(again.error));
        const Wav second = readWav(dir.filePath("again.wav"));
        QVERIFY(second.ok);
        const QString rerun = sampleMismatch(second.samples, wav.samples);
        QVERIFY2(rerun.isEmpty(), qPrintable(rerun));
    }

    void offlineFiltersMatchTheCurve() {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const int rate = 48000;
        const int frames = 24000;
        const size_t settle = 8000;

        auto level = [&](const eq::Bands &bands, double freq) {
            const QString in = dir.filePath(QString("in-%1.wav").arg(freq));
            const QString out = dir.filePath(QString("out-%1-%2.wav").arg(bands[2].freq).arg(freq));
            const auto tone = stereoTone(freq, 0.25, 0.25, frames, rate);
            if (!writeWav(in, tone, 2, rate))
                return QStringLiteral("could not write %1").arg(in);
            const render::Report report = render::file(in, out, chain(bands));
            if (!report.ok)
                return report.error;
            const Wav wav = readWav(out);
            if (!wav.ok)
                return QStringLiteral("could not read %1").arg(out);
            const double inRms = channelRms(tone, 2, 0, settle);
            const double outRms = channelRms(wav.samples, 2, 0, settle);
            if (!(inRms > 0) || !(outRms > 0))
                return QStringLiteral("silent at %1 Hz").arg(freq);
            const double got = 20 * std::log10(outRms / inRms);
            const double expected = eq::response(bands, freq, rate) + eq::autoPreamp(bands, bands);
            if (std::abs(got - expected) >= 0.4)
                return QStringLiteral("%1 Hz: got %2 dB, curve says %3 dB").arg(freq).arg(got).arg(expected);
            return QString();
        };

        eq::Bands highpass = eq::flat();
        highpass[2].type = eq::FilterType::LowShelf;
        highpass[2].freq = 200;
        highpass[2].gain = -12;
        highpass[2].q = 0.71;
        QVERIFY2(level(highpass, 40).isEmpty(), qPrintable(level(highpass, 40)));
        QVERIFY2(level(highpass, 6000).isEmpty(), qPrintable(level(highpass, 6000)));

        eq::Bands lowpass = eq::flat();
        lowpass[8].type = eq::FilterType::HighShelf;
        lowpass[8].freq = 4000;
        lowpass[8].gain = -12;
        lowpass[8].q = 0.71;
        QVERIFY2(level(lowpass, 200).isEmpty(), qPrintable(level(lowpass, 200)));
        QVERIFY2(level(lowpass, 12000).isEmpty(), qPrintable(level(lowpass, 12000)));

        eq::Bands boost = eq::flat();
        boost[5].gain = 12;
        QVERIFY2(level(boost, 1000).isEmpty(), qPrintable(level(boost, 1000)));
        QVERIFY2(level(boost, 100).isEmpty(), qPrintable(level(boost, 100)));
    }

    void offlineBalanceIsSettledFromTheFirstSample() {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const int rate = 48000;
        const auto tone = stereoTone(440, 0.5, 0.5, 512, rate);
        const QString in = dir.filePath("in.wav");
        const QString out = dir.filePath("out.wav");
        QVERIFY(writeWav(in, tone, 2, rate));
        render::Settings settings = chain(eq::flat());
        settings.balance = 100;
        const render::Report report = render::file(in, out, settings);
        QVERIFY2(report.ok, qPrintable(report.error));
        const Wav wav = readWav(out);
        QVERIFY(wav.ok);
        for (int i = 0; i < 64; ++i) {
            QVERIFY2(std::abs(wav.samples[size_t(i) * 2]) < 1e-6, qPrintable(QString::number(wav.samples[size_t(i) * 2])));
            QVERIFY(std::abs(wav.samples[size_t(i) * 2 + 1] - tone[size_t(i) * 2 + 1]) < 1e-6);
        }
    }

    void offlineLeavesExtraChannelsAlone() {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const int rate = 48000;
        const int frames = 2048;
        std::vector<float> tone(size_t(frames) * 3);
        for (int i = 0; i < frames; ++i) {
            const float s = float(0.3 * std::sin(2 * M_PI * 300 * i / rate));
            tone[size_t(i) * 3] = s;
            tone[size_t(i) * 3 + 1] = s;
            tone[size_t(i) * 3 + 2] = 0.2f;
        }
        eq::Bands bands = eq::flat();
        bands[2].type = eq::FilterType::LowShelf;
        bands[2].freq = 500;
        bands[2].gain = -12;
        bands[2].q = 0.71;
        const QString in = dir.filePath("in.wav");
        const QString out = dir.filePath("out.wav");
        QVERIFY(writeWav(in, tone, 3, rate));
        const render::Report report = render::file(in, out, chain(bands));
        QVERIFY2(report.ok, qPrintable(report.error));
        QCOMPARE(report.channels, 3);
        const Wav wav = readWav(out);
        QVERIFY(wav.ok);
        QCOMPARE(wav.channels, 3);
        bool filtered = false;
        for (int i = 1000; i < frames; ++i) {
            QCOMPARE(wav.samples[size_t(i) * 3 + 2], 0.2f);
            if (wav.samples[size_t(i) * 3] != tone[size_t(i) * 3])
                filtered = true;
        }
        QVERIFY(filtered);
    }

    void offlineTrimsIntegerPeaks() {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const int rate = 48000;
        const int frames = 2048;
        std::vector<float> side(size_t(frames) * 2);
        for (int i = 0; i < frames; ++i) {
            const float s = float(0.75 * std::sin(2 * M_PI * 440 * i / rate));
            side[size_t(i) * 2] = s;
            side[size_t(i) * 2 + 1] = -s;
        }
        const QString in = dir.filePath("in.wav");
        QVERIFY(writeWav(in, side, 2, rate));
        render::Settings settings = chain(eq::flat());
        settings.width = 200;

        const QString wavOut = dir.filePath("wide.wav");
        const render::Report wide = render::file(in, wavOut, settings);
        QVERIFY2(wide.ok, qPrintable(wide.error));
        QVERIFY(wide.peak > 1.4);
        QVERIFY(wide.peak < 1.51);
        QCOMPARE(wide.headroomDb, 0.0);
        const Wav kept = readWav(wavOut);
        QVERIFY(kept.ok);
        QVERIFY(peakOf(kept.samples, 0) > 1.4);

        const QString flacOut = dir.filePath("wide.flac");
        const render::Report flac = render::file(in, flacOut, settings);
        QVERIFY2(flac.ok, qPrintable(flac.error));
        QVERIFY(flac.headroomDb > 3.0);
        QVERIFY(flac.headroomDb < 4.0);
        const Wav fitted = readWav(flacOut);
        QVERIFY(fitted.ok);
        QVERIFY(peakOf(fitted.samples, 0) <= 1.0);
        QVERIFY(peakOf(fitted.samples, 0) > 0.99);
    }

    void offlineRejectsABadFile() {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString kept = dir.filePath("keep.wav");
        QFile decoy(kept);
        QVERIFY(decoy.open(QIODevice::WriteOnly));
        decoy.write("keep");
        decoy.close();

        render::Report missing = render::file(dir.filePath("no-such.wav"), dir.filePath("out.wav"), chain(eq::flat()));
        QVERIFY(!missing.ok);
        QVERIFY(missing.error.contains("could not open"));
        QVERIFY(!QFile::exists(dir.filePath("out.wav")));

        const QString text = dir.filePath("notes.txt");
        write(text, "not audio");
        render::Report junk = render::file(text, kept, chain(eq::flat()));
        QVERIFY(!junk.ok);
        QVERIFY(!junk.error.isEmpty());
        QFile still(kept);
        QVERIFY(still.open(QIODevice::ReadOnly));
        QCOMPARE(still.readAll(), QByteArray("keep"));
        QVERIFY(!QFile::exists(dir.filePath(".keep.wav.preamp-partial")));

        QVERIFY(writeWav(dir.filePath("tone.wav"), stereoTone(440, 0.2, 0.2, 64, 48000), 2, 48000));
        render::Report badType = render::file(dir.filePath("tone.wav"), dir.filePath("out.txt"), chain(eq::flat()));
        QVERIFY(!badType.ok);
        QVERIFY(badType.error.contains("unsupported"));

        render::Report same = render::file(dir.filePath("tone.wav"), dir.filePath("tone.wav"), chain(eq::flat()));
        QVERIFY(!same.ok);
        QVERIFY(same.error.contains("same file"));

        render::Settings broken = chain(eq::flat());
        broken.effects.append(render::Effect{QStringLiteral("lv2:http://example.invalid/nope"), true, {}});
        const QString pluginOut = dir.filePath("plugin.wav");
        render::Report plugin = render::file(dir.filePath("tone.wav"), pluginOut, broken);
        QVERIFY(!plugin.ok);
        QVERIFY(plugin.error.contains("not installed"));
        QVERIFY(!QFile::exists(pluginOut));
    }

    void offlineRunsTheEffectChain() {
        const QString id = QStringLiteral("lv2:http://lsp-plug.in/plugins/lv2/compressor_stereo");
        if (!plugins::Catalog::shared().find(id, nullptr))
            QSKIP("lsp-plugins-lv2 is not installed");
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const int rate = 48000;
        const auto tone = stereoTone(1000, 0.02, 0.02, 48000, rate);
        const QString in = dir.filePath("in.wav");
        QVERIFY(writeWav(in, tone, 2, rate));
        render::Settings plain = chain(eq::flat());
        render::Settings pushed = plain;
        render::Effect effect;
        effect.id = id;
        effect.values.insert(QStringLiteral("g_out"), 0.5f);
        pushed.effects.append(effect);
        const render::Report dry = render::file(in, dir.filePath("dry.wav"), plain);
        const render::Report wet = render::file(in, dir.filePath("wet.wav"), pushed);
        QVERIFY2(dry.ok, qPrintable(dry.error));
        QVERIFY2(wet.ok, qPrintable(wet.error));
        const Wav dryWav = readWav(dir.filePath("dry.wav"));
        const Wav wetWav = readWav(dir.filePath("wet.wav"));
        QVERIFY(dryWav.ok && wetWav.ok);
        const double dryPeak = peakOf(dryWav.samples, 24000);
        const double wetPeak = peakOf(wetWav.samples, 24000);
        QVERIFY2(std::abs(wetPeak / dryPeak - 0.5) < 0.05, qPrintable(QString("%1 -> %2").arg(dryPeak).arg(wetPeak)));
    }

    void offlineReadsFlacOggAndMp3() {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const int rate = 48000;
        const int frames = 24000;
        std::vector<float> tone(size_t(frames), 0.f);
        for (int i = 0; i < frames; ++i)
            tone[size_t(i)] = float(0.4 * std::sin(2 * M_PI * 440 * i / rate));
        auto encode = [&](const QString &path, int format) {
            SF_INFO info{};
            info.samplerate = rate;
            info.channels = 1;
            info.format = format;
            SNDFILE *file = sf_open(QFile::encodeName(path).constData(), SFM_WRITE, &info);
            if (!file)
                return false;
            const bool wrote = sf_writef_float(file, tone.data(), frames) == frames;
            return wrote && sf_close(file) == 0;
        };
        QVERIFY(encode(dir.filePath("tone.flac"), SF_FORMAT_FLAC | SF_FORMAT_PCM_24));
        QVERIFY(encode(dir.filePath("tone.ogg"), SF_FORMAT_OGG | SF_FORMAT_VORBIS));
        QVERIFY(encode(dir.filePath("tone.mp3"), SF_FORMAT_MPEG | SF_FORMAT_MPEG_LAYER_III));

        const render::Report flac = render::file(dir.filePath("tone.flac"), dir.filePath("from-flac.wav"), chain(eq::flat()));
        QVERIFY2(flac.ok, qPrintable(flac.error));
        QCOMPARE(flac.sampleRate, rate);
        QCOMPARE(flac.channels, 1);
        const Wav decoded = readWav(dir.filePath("tone.flac"));
        const Wav flacWav = readWav(dir.filePath("from-flac.wav"));
        QVERIFY(decoded.ok && flacWav.ok);
        const QString flacDrift = sampleMismatch(flacWav.samples, decoded.samples);
        QVERIFY2(flacDrift.isEmpty(), qPrintable(flacDrift));

        for (const char *name : {"tone.ogg", "tone.mp3"}) {
            const QString out = dir.filePath(QString(name) + ".wav");
            const render::Report report = render::file(dir.filePath(name), out, chain(eq::flat()));
            QVERIFY2(report.ok, qPrintable(name + QString(": ") + report.error));
            QCOMPARE(report.sampleRate, rate);
            QCOMPARE(report.channels, 1);
            QVERIFY(report.frames > 0);
            const Wav wav = readWav(out);
            QVERIFY(wav.ok);
            QVERIFY2(peakOf(wav.samples, 0) > 0.05, qPrintable(name));
        }
    }

    void offlineAppliesBypassAndRoom() {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const int rate = 48000;
        const int frames = 4096;
        std::vector<float> impulse(size_t(frames) * 2, 0.f);
        impulse[0] = 0.5f;
        impulse[1] = 0.5f;
        const QString in = dir.filePath("impulse.wav");
        QVERIFY(writeWav(in, impulse, 2, rate));

        eq::Bands cut = eq::flat();
        cut[5].gain = -12;
        render::Settings bypassed = chain(cut);
        bypassed.eq = false;
        bypassed.balance = -100;
        const QString bypassOut = dir.filePath("bypass.wav");
        const render::Report bypassReport = render::file(in, bypassOut, bypassed);
        QVERIFY2(bypassReport.ok, qPrintable(bypassReport.error));
        const Wav bypassWav = readWav(bypassOut);
        QVERIFY(bypassWav.ok);
        // Bypass skips EQ and preamp, while balance still silences the right side.
        QVERIFY(std::abs(bypassWav.samples[0] - 0.5f) < 1e-6);
        QVERIFY(std::abs(bypassWav.samples[1]) < 1e-6);

        render::Settings hall = chain(eq::flat());
        hall.room = dsp::Room::Hall;
        const QString hallOut = dir.filePath("hall.wav");
        QVERIFY2(render::file(in, hallOut, hall).ok, "hall render failed");
        const Wav hallWav = readWav(hallOut);
        QVERIFY(hallWav.ok);
        const double hallTail = peakOf(hallWav.samples, 2000);
        QVERIFY2(hallTail > 1e-3, qPrintable(QString::number(hallTail)));

        // A second render on the same thread with a different room must configure its own reverb.
        render::Settings small = chain(eq::flat());
        small.room = dsp::Room::Small;
        const QString smallOut = dir.filePath("small.wav");
        QVERIFY2(render::file(in, smallOut, small).ok, "small room render failed");
        const Wav smallWav = readWav(smallOut);
        QVERIFY(smallWav.ok);
        const double smallTail = peakOf(smallWav.samples, 2000);
        QVERIFY2(smallTail > 1e-4 && smallTail < hallTail, qPrintable(QString("%1 vs %2").arg(smallTail).arg(hallTail)));
    }

    void offlineWritesSupportedFormats() {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const int rate = 48000;
        const auto tone = stereoTone(440, 0.4, 0.4, 12000, rate);
        const QString in = dir.filePath("in.wav");
        QVERIFY(writeWav(in, tone, 2, rate));

        for (const char *ext : {"aiff", "caf", "w64", "ogg", "mp3"}) {
            const QString out = dir.filePath(QString("out.%1").arg(ext));
            const render::Report report = render::file(in, out, chain(eq::flat()));
            QVERIFY2(report.ok, qPrintable(QString(ext) + ": " + report.error));
            QCOMPARE(report.format, QString(ext));
            QCOMPARE(report.sampleRate, rate);
            QCOMPARE(report.channels, 2);
            QVERIFY(report.frames == 12000);
            const Wav back = readWav(out);
            QVERIFY2(back.ok, ext);
            QCOMPARE(back.rate, rate);
            QCOMPARE(back.channels, 2);
            QVERIFY2(peakOf(back.samples, 0) > 0.1, ext);
        }
    }
};

QTEST_MAIN(PreampTests)
#include "preamp_tests.moc"
