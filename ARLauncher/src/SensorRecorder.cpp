#include "SensorRecorder.h"

#include <glm/gtc/packing.hpp>

#include <cmath>
#include <cstring>
#include <iostream>
#include <vector>

namespace {

constexpr char kMagic[8] = {'G', 'L', 'S', 'K', 'R', 'E', 'C', '1'};

template <typename T>
void put(std::vector<uint8_t>& out, const T& v)
{
    const uint8_t* p = reinterpret_cast<const uint8_t*>(&v);
    out.insert(out.end(), p, p + sizeof(T));
}

} // namespace

SensorRecorder::~SensorRecorder()
{
    stop();
}

bool SensorRecorder::start(const std::string& path, bool withDepth)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    if (m_file) std::fclose(m_file);
    m_file = std::fopen(path.c_str(), "wb");
    if (!m_file) {
        std::cerr << "[REC] cannot open " << path << std::endl;
        return false;
    }
    std::setvbuf(m_file, nullptr, _IOFBF, 1 << 20);
    m_path = path;
    m_withDepth = withDepth;
    m_bytes = 0;
    std::fwrite(kMagic, 1, sizeof(kMagic), m_file);
    m_bytes += sizeof(kMagic);
    return true;
}

void SensorRecorder::stop()
{
    std::lock_guard<std::mutex> lock(m_mutex);
    if (!m_file) return;
    std::fflush(m_file);
    std::fclose(m_file);
    std::cout << "[REC] saved " << m_path << " (" << (m_bytes / (1024 * 1024)) << " MB)" << std::endl;
    m_file = nullptr;
    m_path.clear();
}

bool SensorRecorder::active() const
{
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_file != nullptr;
}

void SensorRecorder::write(uint8_t type, const void* data, size_t size)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    if (!m_file) return;
    const uint8_t header[5] = {type,
                               uint8_t(size & 0xFF),
                               uint8_t((size >> 8) & 0xFF),
                               uint8_t((size >> 16) & 0xFF),
                               uint8_t((size >> 24) & 0xFF)};
    std::fwrite(header, 1, sizeof(header), m_file);
    std::fwrite(data, 1, size, m_file);
    m_bytes += sizeof(header) + size;
}

void SensorRecorder::writeImu(int64_t tNs, const float gyro[3], const float accel[3], bool hasAccel)
{
    std::vector<uint8_t> b;
    b.reserve(36);
    put(b, tNs);
    for (int i = 0; i < 3; ++i) put(b, gyro[i]);
    for (int i = 0; i < 3; ++i) put(b, accel[i]);
    const uint8_t flags[4] = {uint8_t(hasAccel ? 1 : 0), 0, 0, 0};
    b.insert(b.end(), flags, flags + 4);
    write(Imu, b.data(), b.size());
}

void SensorRecorder::writeDepth(int64_t tNs, int width, int height, float fx, float fy, float cx, float cy, const float* depth)
{
    if (!withDepth() || !depth || width <= 0 || height <= 0) return;
    const size_t n = size_t(width) * size_t(height);
    std::vector<uint8_t> b;
    b.reserve(28 + n * 2);
    put(b, tNs);
    put(b, uint16_t(width));
    put(b, uint16_t(height));
    put(b, fx);
    put(b, fy);
    put(b, cx);
    put(b, cy);
    for (size_t i = 0; i < n; ++i) put(b, glm::packHalf1x16(std::isfinite(depth[i]) ? depth[i] : 0.0f));
    write(Depth, b.data(), b.size());
}

void SensorRecorder::writePose(int64_t tNs, bool sixDof, bool lidarOk, float rmseMm, float inlierRatio, int validPoints,
                               const double pos[3], const double quatWxyz[4])
{
    std::vector<uint8_t> b;
    b.reserve(80);
    put(b, tNs);
    const uint8_t flags[4] = {uint8_t(sixDof ? 1 : 0), uint8_t(lidarOk ? 1 : 0), 0, 0};
    b.insert(b.end(), flags, flags + 4);
    put(b, rmseMm);
    put(b, inlierRatio);
    put(b, uint32_t(validPoints < 0 ? 0 : validPoints));
    for (int i = 0; i < 3; ++i) put(b, pos[i]);
    for (int i = 0; i < 4; ++i) put(b, quatWxyz[i]);
    write(Pose, b.data(), b.size());
}

void SensorRecorder::writeMarker(int64_t phoneNs, int64_t pcNs, int stage)
{
    std::vector<uint8_t> b;
    b.reserve(20);
    put(b, phoneNs);
    put(b, pcNs);
    put(b, int32_t(stage));
    write(Marker, b.data(), b.size());
}

void SensorRecorder::writeMeta(const std::string& text)
{
    write(Meta, text.data(), text.size());
}

void SensorRecorder::writeState(const StreamStateSnapshot& s)
{
    std::vector<uint8_t> b;
    b.reserve(128 + s.mode.size());
    put(b, s.pcNs);
    put(b, s.phoneNs);
    const uint8_t flags[8] = {uint8_t(s.connected), uint8_t(s.protocolV2), uint8_t(s.clockValid), uint8_t(s.lidarTracking),
                              uint8_t(s.occlusion), uint8_t(s.reprojection), uint8_t(s.prediction), 0};
    b.insert(b.end(), flags, flags + 8);
    put(b, s.clockOffsetMs);
    put(b, s.imuHz);
    put(b, s.videoFpsReceived);
    put(b, s.videoFpsDecoded);
    put(b, s.megabits);
    put(b, s.captureToDecodedMs);
    put(b, s.videoW);
    put(b, s.videoH);
    put(b, s.depthW);
    put(b, s.depthH);
    put(b, s.depthFps);
    put(b, s.mountRollDeg);
    put(b, s.lidarRmseMm);
    put(b, s.lidarInlier);
    put(b, s.keyframes);
    put(b, uint16_t(s.mode.size()));
    b.insert(b.end(), s.mode.begin(), s.mode.end());
    write(State, b.data(), b.size());
}
