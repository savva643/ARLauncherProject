#ifndef SENSOR_RECORDER_H
#define SENSOR_RECORDER_H

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <mutex>
#include <string>

/// Запись датчиков для проверки трекинга «по линейке»: IMU, карты глубины, позы трекера и метки этапов.
/// Файл: "GLSKREC1" + записи [тип u8][размер u32][данные], little-endian. Разбор — tools/record_session.py.
/// Снимок состояния потока и трекинга (раз в полсекунды): подключён ли телефон, что с видео, IMU и глубиной
struct StreamStateSnapshot {
    int64_t pcNs = 0;
    int64_t phoneNs = 0;
    bool connected = false;
    bool protocolV2 = false;
    bool clockValid = false;
    bool lidarTracking = false;
    bool occlusion = false;
    bool reprojection = false;
    bool prediction = false;
    double clockOffsetMs = 0.0;
    double imuHz = 0.0;
    double videoFpsReceived = 0.0;
    double videoFpsDecoded = 0.0;
    double megabits = 0.0;
    double captureToDecodedMs = 0.0;
    uint32_t videoW = 0;
    uint32_t videoH = 0;
    uint16_t depthW = 0;
    uint16_t depthH = 0;
    float depthFps = 0.0f;
    int32_t mountRollDeg = 0;
    float lidarRmseMm = 0.0f;
    float lidarInlier = 0.0f;
    int32_t keyframes = 0;
    std::string mode;
};

class SensorRecorder {
public:
    enum Type : uint8_t { Imu = 1, Depth = 2, Pose = 3, Marker = 4, Meta = 5, State = 6 };

    SensorRecorder() = default;
    ~SensorRecorder();

    SensorRecorder(const SensorRecorder&) = delete;
    SensorRecorder& operator=(const SensorRecorder&) = delete;

    bool start(const std::string& path, bool withDepth);
    void stop();
    bool active() const;
    bool withDepth() const { return m_withDepth; }
    const std::string& path() const { return m_path; }

    void writeImu(int64_t tNs, const float gyro[3], const float accel[3], bool hasAccel);
    void writeDepth(int64_t tNs, int width, int height, float fx, float fy, float cx, float cy, const float* depth);
    void writePose(int64_t tNs, bool sixDof, bool lidarOk, float rmseMm, float inlierRatio, int validPoints,
                   const double pos[3], const double quatWxyz[4]);
    void writeMarker(int64_t phoneNs, int64_t pcNs, int stage);
    void writeMeta(const std::string& text);
    void writeState(const StreamStateSnapshot& s);

private:
    void write(uint8_t type, const void* data, size_t size);

    mutable std::mutex m_mutex;
    std::FILE* m_file = nullptr;
    std::string m_path;
    bool m_withDepth = true;
    uint64_t m_bytes = 0;
};

#endif // SENSOR_RECORDER_H
