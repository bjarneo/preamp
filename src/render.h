#pragma once

// Offline render of the chain the audio thread runs. A file is cut into
// fixed blocks and handed to dsp::Processor, so the biquads, the effects,
// the width, the room and the balance are the live ones. Gains settle on a
// silent block first: a parameter change ramps across one live block, and
// by the time you export, that ramp is over. The file is the settled chain.
//
// The device volume and each app's volume stay out. They are playback, not
// the chain. A plugin that cares about the block size can still differ from
// a live quantum; the biquads do not.

#include "dsp.h"
#include "plugins.h"

#include <QJsonObject>
#include <QString>
#include <cstdint>
#include <functional>

namespace render {

constexpr uint32_t BlockFrames = 1024;

struct Effect {
    QString id;
    bool on = true;
    plugins::Values values;
};

// Width is a percent and balance is -100 to 100, as the daemon stores them.
struct Settings {
    eq::Bands left;
    eq::Bands right;
    bool eq = true;
    double width = 100;
    double balance = 0;
    dsp::Room room = dsp::Room::Off;
    QVector<Effect> effects;
};

struct Report {
    bool ok = false;
    QString error;
    int sampleRate = 0;
    int channels = 0;
    qint64 frames = 0;
    double peak = 0;       // linear, before a trim that fits an integer file
    double headroomDb = 0; // 0 when the file keeps every processed sample
    QString format;
};

Settings fromState(const QJsonObject &state);

// The daemon stores a control only when it differs from the plugin's
// default. Defaults stay with the instance, so one that scales with the
// sample rate is computed at the file's rate.
void keepOverride(Settings &settings, int index, const QString &symbol, double value, double def);

// `query(index)` is the pluginParams reply for that effect. The first reply
// that is not ok is the returned error.
QString loadOverrides(Settings &settings, const std::function<QJsonObject(int)> &query);

// Reads any file libsndfile can open and writes one it can encode. WAV,
// AIFF and CAF are 32-bit float, so a peak past full scale is kept. FLAC is
// 24-bit. OGG and MP3 are lossy. An integer or lossy file whose peak would
// clip is turned down by one constant gain. A mono file is fed to both
// sides and folded back to mono. Channels past the stereo pair are copied.
Report file(const QString &input, const QString &output, const Settings &settings);

} // namespace render
