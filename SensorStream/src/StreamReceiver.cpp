#include "SensorStream/StreamReceiver.h"
#include "SensorStream/VideoDecoder.h"

#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/uio.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cmath>
#include <cstring>
#include <iomanip>
#include <iostream>

namespace sensorstream {

namespace {
constexpr size_t kMaxClients = 8;
constexpr size_t kMaxDecodeQueue = 6;     // больше — значит декодер не успевает: ждём keyframe
constexpr size_t kPoolSize = 4;
constexpr float kGravity = 9.80665f;
} // namespace

StreamReceiver::StreamReceiver() = default;

StreamReceiver::~StreamReceiver()
{
    stop();
}

bool StreamReceiver::openListener(uint16_t port)
{
    int fd = ::socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return false;
    int one = 1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));

    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_ANY);   // все интерфейсы, включая USB-модем iPhone
    addr.sin_port = htons(port);
    if (::bind(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) < 0 || ::listen(fd, 4) < 0) {
        std::cerr << "[SensorStream] cannot listen on port " << port << ": " << std::strerror(errno) << std::endl;
        ::close(fd);
        return false;
    }
    fcntl(fd, F_SETFL, fcntl(fd, F_GETFL) | O_NONBLOCK);
    m_listeners.push_back(fd);
    std::cout << "[SensorStream] listening on 0.0.0.0:" << port << std::endl;
    return true;
}

bool StreamReceiver::start(const Config& config)
{
    if (m_running) return true;
    m_config = config;

    for (uint16_t port : config.ports) openListener(port);
    if (m_listeners.empty()) return false;

    m_statsWindowStart = pcNowNs();
    m_running = true;
    m_netThread = std::thread(&StreamReceiver::networkLoop, this);
    m_decodeThread = std::thread(&StreamReceiver::decodeLoop, this);
    return true;
}

void StreamReceiver::stop()
{
    if (!m_running) return;
    m_running = false;
    m_queueCv.notify_all();
    if (m_netThread.joinable()) m_netThread.join();
    if (m_decodeThread.joinable()) m_decodeThread.join();
    for (int fd : m_listeners) ::close(fd);
    m_listeners.clear();
    for (auto& c : m_clients) closeClient(c);
    m_clients.clear();
}

VideoFramePtr StreamReceiver::latestVideoFrame() const
{
    std::lock_guard<std::mutex> lock(m_latestMutex);
    return m_latest;
}

StreamStats StreamReceiver::stats() const
{
    std::lock_guard<std::mutex> lock(m_statsMutex);
    return m_stats;
}

// ---------------------------------------------------------------- network

void StreamReceiver::closeClient(Client& c)
{
    if (c.fd >= 0) {
        if (m_returnFd.load() == c.fd) {
            // Отправитель не должен писать в закрытый (или уже переиспользованный) дескриптор
            std::lock_guard<std::mutex> lock(m_sendMutex);
            m_returnFd = -1;
            DisplayRequest off;
            {
                std::lock_guard<std::mutex> dl(m_displayMutex);
                m_display = off;
            }
            if (m_onDisplay) m_onDisplay(off);
        }
        ::close(c.fd);
        if (c.streaming && m_config.verbose) std::cout << "[SensorStream] iPhone disconnected" << std::endl;
    }
    c.fd = -1;
}

void StreamReceiver::networkLoop()
{
    std::vector<pollfd> fds;
    std::vector<uint8_t> chunk(1 << 20);

    while (m_running) {
        fds.clear();
        for (int l : m_listeners) fds.push_back({l, POLLIN, 0});
        for (auto& c : m_clients) fds.push_back({c.fd, POLLIN, 0});

        int ready = ::poll(fds.data(), fds.size(), 100);
        if (ready < 0 && errno != EINTR) break;

        size_t idx = 0;
        for (; idx < m_listeners.size(); ++idx) {
            if (!(fds[idx].revents & POLLIN)) continue;
            sockaddr_in peer{};
            socklen_t len = sizeof(peer);
            int fd = ::accept(m_listeners[idx], reinterpret_cast<sockaddr*>(&peer), &len);
            if (fd < 0) continue;
            if (m_clients.size() >= kMaxClients) { ::close(fd); continue; }
            int one = 1;
            setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
            int rcvbuf = 8 * 1024 * 1024;
            setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &rcvbuf, sizeof(rcvbuf));
            Client c;
            c.fd = fd;
            c.buffer.reserve(4 << 20);
            m_clients.push_back(std::move(c));
            if (m_config.verbose) {
                char ip[INET_ADDRSTRLEN] = {};
                inet_ntop(AF_INET, &peer.sin_addr, ip, sizeof(ip));
                std::cout << "[SensorStream] connection from " << ip << std::endl;
            }
        }

        for (size_t ci = 0; ci < m_clients.size(); ++ci, ++idx) {
            Client& c = m_clients[ci];
            if (idx >= fds.size() || !(fds[idx].revents & (POLLIN | POLLHUP | POLLERR))) continue;
            ssize_t n = ::recv(c.fd, chunk.data(), chunk.size(), 0);
            if (n <= 0) {
                if (c.streaming) {
                    std::lock_guard<std::mutex> lock(m_queueMutex);
                    m_queue.clear();
                    m_waitKeyframe = true;
                    m_resetDecoder = true;
                }
                closeClient(c);
                continue;
            }
            m_bytesRx += static_cast<uint64_t>(n);
            c.buffer.insert(c.buffer.end(), chunk.data(), chunk.data() + n);
            processBuffer(c);
        }

        m_clients.erase(std::remove_if(m_clients.begin(), m_clients.end(),
                                       [](const Client& c) { return c.fd < 0; }),
                        m_clients.end());
        updateStats();
    }
}

void StreamReceiver::processBuffer(Client& c)
{
    while (c.buffer.size() - c.readPos >= kPacketHeaderSize) {
        const uint8_t* h = c.buffer.data() + c.readPos;
        const uint8_t type = h[0];
        const uint32_t size = rdU32BE(h + 9);
        if (size > kMaxPayloadSize) {
            std::cerr << "[SensorStream] corrupt stream (payload " << size << "), dropping connection" << std::endl;
            closeClient(c);
            return;
        }
        if (c.buffer.size() - c.readPos < kPacketHeaderSize + size) break;
        handlePacket(c, type, h + kPacketHeaderSize, size);
        if (c.fd < 0) return;
        c.readPos += kPacketHeaderSize + size;
    }
    // сдвиг буфера, когда прочитана заметная часть
    if (c.readPos > 0 && (c.readPos == c.buffer.size() || c.readPos > (1u << 20))) {
        c.buffer.erase(c.buffer.begin(), c.buffer.begin() + static_cast<long>(c.readPos));
        c.readPos = 0;
    }
}

void StreamReceiver::handlePacket(Client& c, uint8_t type, const uint8_t* p, size_t n)
{
    switch (static_cast<PacketType>(type)) {
    case PacketType::Hello:
        c.streaming = true;
        handleHello(p, n);
        break;
    case PacketType::Video:
        c.streaming = true;
        handleVideo(p, n);
        break;
    case PacketType::Imu:
        c.streaming = true;
        handleImu(p, n);
        break;
    case PacketType::Depth:
        handleDepth(p, n);
        break;
    case PacketType::Audio:
        handleAudio(p, n);
        break;
    case PacketType::DisplayRequest:
        handleDisplay(c, p, n);
        break;
    case PacketType::ReturnAck:
        handleAck(p, n);
        break;
    case PacketType::EyeImage:
        handleEye(p, n);
        break;
    case PacketType::LegacyJpeg:
        c.streaming = true;
        handleLegacyJpeg(p, n);
        break;
    case PacketType::LegacyImu:
        c.streaming = true;
        handleLegacyImu(p, n);
        break;
    default:
        break;   // ориентация/облака точек старого формата и т.п. — не нужны
    }
}

void StreamReceiver::handleHello(const uint8_t* p, size_t n)
{
    if (n < 16 || std::memcmp(p, "GLSK", 4) != 0) return;
    const uint16_t version = rdU16(p + 4);
    const int64_t phoneNow = rdI64(p + 8);
    m_clock.reset();
    m_clock.addSample(phoneNow, pcNowNs());
    m_protocolV2 = true;
    m_haveAccel = false;
    {
        std::lock_guard<std::mutex> lock(m_queueMutex);
        m_queue.clear();
        m_waitKeyframe = true;
        m_resetDecoder = true;
    }
    if (m_config.verbose) std::cout << "[SensorStream] iPhone stream started, protocol v" << version << std::endl;
}

void StreamReceiver::handleVideo(const uint8_t* p, size_t n)
{
    if (n < kVideoHeaderSize) return;
    EncodedFrame f;
    f.codec = static_cast<VideoCodec>(p[0]);
    f.flags = p[1];
    f.keyframe = (f.flags & kVideoFlagKeyframe) != 0;
    f.width = rdU16(p + 4);
    f.height = rdU16(p + 6);
    f.ptsNs = rdI64(p + 8);
    f.fx = rdF32(p + 16);
    f.fy = rdF32(p + 20);
    f.cx = rdF32(p + 24);
    f.cy = rdF32(p + 28);
    f.exposureUs = rdU32(p + 32);
    f.data.assign(p + kVideoHeaderSize, p + n);
    m_protocolV2 = true;
    ++m_videoRx;
    queueEncoded(std::move(f));
}

void StreamReceiver::emitGyro(int64_t tNs, const float g[3], const float* accel)
{
    ImuSample s;
    s.tNs = tNs;
    std::memcpy(s.gyro, g, sizeof(s.gyro));
    if (accel) {
        std::memcpy(s.accel, accel, sizeof(s.accel));
        s.hasAccel = true;
    } else if (m_haveAccel) {
        std::memcpy(s.accel, m_lastAccel, sizeof(s.accel));
        s.hasAccel = true;
    }
    ++m_imuRx;
    if (m_onImu) m_onImu(s);
}

void StreamReceiver::handleImu(const uint8_t* p, size_t n)
{
    if (n < kImuHeaderSize) return;
    const uint16_t count = rdU16(p);
    const int64_t sendNs = rdI64(p + 8);
    m_clock.addSample(sendNs, pcNowNs());
    m_protocolV2 = true;

    if (n < kImuHeaderSize + size_t(count) * kImuRecordSize) return;
    const uint8_t* r = p + kImuHeaderSize;

    // Акселерометр для каждого gyro-сэмпла берём ближайший по времени: в пачке могут быть записи
    // разного вида, и «последний» аксель мог быть позже гироскопа или прийти из прошлой пачки
    struct AccelRec {
        int64_t t;
        float v[3];
    };
    AccelRec accels[32];
    int nAccel = 0;
    for (uint16_t i = 0; i < count; ++i) {
        const uint8_t* e = r + size_t(i) * kImuRecordSize;
        if (static_cast<ImuKind>(e[8]) == ImuKind::Accel) {
            if (nAccel < 32) {
                accels[nAccel].t = rdI64(e);
                accels[nAccel].v[0] = rdF32(e + 12);
                accels[nAccel].v[1] = rdF32(e + 16);
                accels[nAccel].v[2] = rdF32(e + 20);
                ++nAccel;
            }
            m_lastAccel[0] = rdF32(e + 12);
            m_lastAccel[1] = rdF32(e + 16);
            m_lastAccel[2] = rdF32(e + 20);
            m_haveAccel = true;
        }
    }
    for (uint16_t i = 0; i < count; ++i) {
        const uint8_t* e = r + size_t(i) * kImuRecordSize;
        const int64_t t = rdI64(e);
        const float v[3] = {rdF32(e + 12), rdF32(e + 16), rdF32(e + 20)};
        switch (static_cast<ImuKind>(e[8])) {
        case ImuKind::Gyro: {
            const float* nearest = nullptr;
            int64_t best = 0;
            for (int k = 0; k < nAccel; ++k) {
                const int64_t d = accels[k].t > t ? accels[k].t - t : t - accels[k].t;
                if (!nearest || d < best) {
                    best = d;
                    nearest = accels[k].v;
                }
            }
            // дальше 100 мс — аксель не относится к этому сэмплу, берём последний известный
            emitGyro(t, v, (nearest && best <= 100'000'000LL) ? nearest : nullptr);
            break;
        }
        case ImuKind::Mag:
            if (m_onMag) {
                MagSample m;
                m.tNs = t;
                std::memcpy(m.field, v, sizeof(v));
                m_onMag(m);
            }
            break;
        default:
            break;
        }
    }
}

void StreamReceiver::handleAudio(const uint8_t* p, size_t n)
{
    if (n < kAudioHeaderSize || p[13] != kAudioFormatPcm16) return;
    AudioChunk a;
    a.tNs = rdI64(p);
    a.sampleRate = int(rdU32(p + 8));
    a.channels = std::max(1, int(p[12]));
    const size_t count = (n - kAudioHeaderSize) / 2;
    a.samples.resize(count);
    for (size_t i = 0; i < count; ++i) a.samples[i] = int16_t(rdU16(p + kAudioHeaderSize + 2 * i));
    m_audioSamplesRx += count / size_t(a.channels);
    if (m_onAudio) m_onAudio(a);
}

void StreamReceiver::handleDisplay(Client& c, const uint8_t* p, size_t n)
{
    if (n < kDisplayRequestSize) return;
    DisplayRequest r;
    r.mode = std::min<int>(p[0], int(ReturnMode::StereoLens));
    r.localCamera = (p[1] & kDisplayFlagLocalCamera) != 0;
    r.hevc = (p[1] & kDisplayFlagHevc) != 0;
    r.width = rdU16(p + 2) & ~1;
    r.height = rdU16(p + 4) & ~1;
    r.fps = std::max<int>(1, rdU16(p + 6));
    r.bitrateKbps = int(std::max<uint32_t>(500, rdU32(p + 8)));
    r.tanX = rdF32(p + 12);
    r.tanY = rdF32(p + 16);
    r.ipd = rdF32(p + 20);
    r.refreshHz = rdF32(p + 24);
    r.phoneTimeNs = rdI64(p + 32);
    if (!(r.tanX >= 0.0f && r.tanX < 10.0f)) r.tanX = 0.0f;
    if (!(r.tanY >= 0.0f && r.tanY < 10.0f)) r.tanY = 0.0f;
    if (!(r.ipd > 0.04f && r.ipd < 0.09f)) r.ipd = 0.063f;
    if (!(r.refreshHz > 20.0f && r.refreshHz < 500.0f)) r.refreshHz = 60.0f;
    if (r.width < 64 || r.height < 64) r.mode = 0;
    {
        std::lock_guard<std::mutex> lock(m_sendMutex);
        m_returnFd = r.mode ? c.fd : -1;
    }
    if (r.mode) {
        // Отправка без бесконечной блокировки: телефон перестал читать — ошибка, кадр теряется
        timeval tv{0, 250000};
        setsockopt(c.fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
        int sndbuf = 2 * 1024 * 1024;
        setsockopt(c.fd, SOL_SOCKET, SO_SNDBUF, &sndbuf, sizeof(sndbuf));
    }
    {
        std::lock_guard<std::mutex> lock(m_displayMutex);
        m_display = r;
    }
    if (m_config.verbose) {
        static const char* names[] = {"off", "mono", "stereo", "stereo+lens"};
        std::cout << "[SensorStream] phone display: " << names[r.mode] << " " << r.width << "x" << r.height << " @" << r.fps
                  << " fps, " << r.bitrateKbps / 1000.0 << " Mbit/s" << (r.localCamera ? ", phone camera background" : "")
                  << std::endl;
    }
    if (m_onDisplay) m_onDisplay(r);
}

void StreamReceiver::handleAck(const uint8_t* p, size_t n)
{
    if (n < kReturnAckSize) return;
    ReturnAck a;
    a.frameId = rdU32(p);
    a.needKeyframe = (p[4] & kAckFlagNeedKeyframe) != 0;
    a.receivedNs = rdI64(p + 8);
    a.displayNs = rdI64(p + 16);
    a.decodeUs = rdU32(p + 24);
    if (m_onAck) m_onAck(a);
}

DisplayRequest StreamReceiver::displayRequest() const
{
    std::lock_guard<std::mutex> lock(m_displayMutex);
    return m_display;
}

bool StreamReceiver::sendToPhone(PacketType type, const uint8_t* payload, size_t size)
{
    std::lock_guard<std::mutex> lock(m_sendMutex);
    const int fd = m_returnFd.load();
    if (fd < 0) return false;
    uint8_t header[kPacketHeaderSize];
    header[0] = static_cast<uint8_t>(type);
    wrU64BE(header + 1, ++m_sendSequence);
    wrU32BE(header + 9, static_cast<uint32_t>(size));
    iovec parts[2] = {{header, sizeof(header)}, {const_cast<uint8_t*>(payload), size}};
    size_t total = sizeof(header) + size, sent = 0;
    while (sent < total) {
        // Остаток после частичной записи
        iovec iov[2];
        int count = 0;
        size_t skip = sent;
        for (const auto& part : parts) {
            if (skip >= part.iov_len) { skip -= part.iov_len; continue; }
            iov[count].iov_base = static_cast<uint8_t*>(part.iov_base) + skip;
            iov[count].iov_len = part.iov_len - skip;
            skip = 0;
            ++count;
        }
        msghdr msg{};
        msg.msg_iov = iov;
        msg.msg_iovlen = size_t(count);
        const ssize_t n = ::sendmsg(fd, &msg, MSG_NOSIGNAL);
        if (n < 0) {
            if (errno == EINTR) continue;
            // Таймаут посреди пакета ломает поток: закрываем запись, сетевой поток увидит обрыв
            if (sent > 0 || errno != EAGAIN) ::shutdown(fd, SHUT_RDWR);
            return false;
        }
        sent += size_t(n);
    }
    return true;
}

void StreamReceiver::handleEye(const uint8_t* p, size_t n)
{
    if (n < kEyeHeaderSize || p[9] != kEyeFormatGray8) return;
    EyeImage e;
    e.tNs = rdI64(p);
    e.eye = p[8];
    e.width = rdU16(p + 10);
    e.height = rdU16(p + 12);
    if (e.width <= 0 || e.height <= 0 || n < kEyeHeaderSize + size_t(e.width) * e.height) return;
    e.pixels.assign(p + kEyeHeaderSize, p + kEyeHeaderSize + size_t(e.width) * e.height);
    ++m_eyeRx;
    if (m_onEye) m_onEye(e);
}

void StreamReceiver::handleDepth(const uint8_t* p, size_t n)
{
    if (n < kDepthHeaderSize || !m_onDepth) return;
    DepthFrame d;
    d.tNs = rdI64(p);
    d.width = rdU16(p + 8);
    d.height = rdU16(p + 10);
    const uint8_t format = p[12];
    d.fx = rdF32(p + 16);
    d.fy = rdF32(p + 20);
    d.cx = rdF32(p + 24);
    d.cy = rdF32(p + 28);
    const size_t count = size_t(d.width) * d.height;
    const uint8_t* data = p + kDepthHeaderSize;
    const size_t bytes = n - kDepthHeaderSize;
    d.depth.resize(count);
    if (format == 0 && bytes >= count * 2) {
        for (size_t i = 0; i < count; ++i) d.depth[i] = halfToFloat(rdU16(data + 2 * i));
    } else if (format == 1 && bytes >= count * 4) {
        for (size_t i = 0; i < count; ++i) d.depth[i] = rdF32(data + 4 * i);
    } else {
        if (m_depthWarned < 5) {
            ++m_depthWarned;
            std::cerr << "[DEPTH] unsupported format " << int(format) << " (" << bytes << " bytes for " << count
                      << " px) - frame dropped" << std::endl;
        }
        return;
    }
    ++m_depthRx;
    // Раз в 2 с — сводка: сколько в карте ненулевых точек и сколько дальше 15 см, диапазон. Пустая карта
    // (камера смотрит в стол вплотную или глубина не доходит) видна сразу, без гадания по симптомам
    {
        const int64_t now = pcNowNs();
        if (now - m_depthStatT > 2'000'000'000LL) {
            m_depthStatT = now;
            size_t nonzero = 0, far = 0;
            float mn = 1e9f, mx = 0.0f;
            for (float v : d.depth) {
                if (!std::isfinite(v) || v <= 0.0f) continue;
                ++nonzero;
                mn = std::min(mn, v);
                mx = std::max(mx, v);
                if (v > 0.15f) ++far;
            }
            std::cout << "[DEPTH] " << d.width << "x" << d.height << ": nonzero " << nonzero << "/" << count
                      << ", >15 cm " << far;
            if (nonzero) std::cout << ", range " << mn << ".." << mx << " m";
            std::cout << std::endl;
        }
    }
    if (m_depthLogged < 5) {
        ++m_depthLogged;
        // первые кадры: формат, интринсики и диапазон глубины — сразу видно, доходят ли данные и в каких единицах
        std::vector<float> valid;
        valid.reserve(count);
        for (float v : d.depth)
            if (std::isfinite(v) && v > 0.05f) valid.push_back(v);
        float mn = 0.0f, md = 0.0f, mx = 0.0f;
        if (!valid.empty()) {
            std::sort(valid.begin(), valid.end());
            mn = valid.front();
            mx = valid.back();
            md = valid[valid.size() / 2];
        }
        std::cout << "[DEPTH] frame " << d.width << "x" << d.height << " format " << int(format) << ", fx=" << d.fx
                  << " fy=" << d.fy << " cx=" << d.cx << " cy=" << d.cy << ", valid " << valid.size() << "/" << count
                  << ", depth min " << mn << " median " << md << " max " << mx << " m" << std::endl;
    }
    m_onDepth(d);
}

// Совместимость со старым ARStreamer: JPEG без метаданных
void StreamReceiver::handleLegacyJpeg(const uint8_t* p, size_t n)
{
    if (n < 4 || p[0] != 0xFF || p[1] != 0xD8) return;
    const int64_t now = pcNowNs();
    if (!m_protocolV2) m_clock.addSample(now, now);
    EncodedFrame f;
    f.codec = VideoCodec::JPEG;
    f.keyframe = true;
    f.ptsNs = now;
    f.data.assign(p, p + n);
    ++m_videoRx;
    queueEncoded(std::move(f));
}

// Совместимость: старый пакет 0x03 (fused CMDeviceMotion: userAccel, rotationRate, gravity, mag в g)
void StreamReceiver::handleLegacyImu(const uint8_t* p, size_t n)
{
    if (n < 104 || m_protocolV2) return;
    const int64_t now = pcNowNs();
    m_clock.addSample(now, now);
    double v[12];
    for (int i = 0; i < 12; ++i) v[i] = rdF64(p + 8 + 8 * i);
    for (int i = 0; i < 3; ++i) m_lastAccel[i] = float(-(v[i] + v[6 + i]) * kGravity);
    m_haveAccel = true;
    const float g[3] = {float(v[3]), float(v[4]), float(v[5])};
    emitGyro(now, g);
}

// ---------------------------------------------------------------- decode

void StreamReceiver::queueEncoded(EncodedFrame&& f)
{
    std::lock_guard<std::mutex> lock(m_queueMutex);
    if (m_waitKeyframe && !f.keyframe) {
        ++m_droppedDecoder;
        return;
    }
    if (m_queue.size() >= kMaxDecodeQueue) {
        // Декодер отстаёт: выкидываем всё и ждём следующий keyframe — задержка не растёт
        m_droppedDecoder += m_queue.size() + 1;
        m_queue.clear();
        m_waitKeyframe = true;
        if (!f.keyframe) return;
    }
    if (f.keyframe) m_waitKeyframe = false;
    m_queue.push_back(std::move(f));
    m_queueCv.notify_one();
}

std::shared_ptr<VideoFrame> StreamReceiver::acquirePoolFrame()
{
    for (auto& f : m_pool) {
        if (f.use_count() == 1) return f;   // никто (рендер) его больше не держит
    }
    auto f = std::make_shared<VideoFrame>();
    if (m_pool.size() < kPoolSize * 2) m_pool.push_back(f);
    return f;
}

void StreamReceiver::decodeLoop()
{
    VideoDecoder decoder;
    while (m_running) {
        EncodedFrame f;
        {
            std::unique_lock<std::mutex> lock(m_queueMutex);
            m_queueCv.wait_for(lock, std::chrono::milliseconds(100),
                               [this] { return !m_queue.empty() || !m_running; });
            if (!m_running) break;
            if (m_queue.empty()) continue;
            f = std::move(m_queue.front());
            m_queue.pop_front();
        }
        if (m_resetDecoder.exchange(false)) decoder.reset();

        auto frame = acquirePoolFrame();
        const int64_t t0 = pcNowNs();
        if (!decoder.decode(f.codec, f.data.data(), f.data.size(), f.ptsNs, *frame)) continue;
        const int64_t t1 = pcNowNs();

        // Интринсики приходят для разрешения кадра на телефоне; если фолбэк JPEG без них — оценка 60° HFOV
        if (f.fx > 0) {
            const float sx = f.width > 0 ? float(frame->width) / float(f.width) : 1.0f;
            const float sy = f.height > 0 ? float(frame->height) / float(f.height) : 1.0f;
            frame->fx = f.fx * sx;
            frame->fy = f.fy * sy;
            frame->cx = f.cx * sx;
            frame->cy = f.cy * sy;
        } else {
            const float fpx = float(frame->width) * 0.5f / std::tan(30.0f * 3.14159265f / 180.0f);
            frame->fx = frame->fy = fpx;
            frame->cx = frame->width * 0.5f;
            frame->cy = frame->height * 0.5f;
        }
        frame->ptsNs = f.ptsNs;
        frame->pcPtsNs = m_clock.phoneToPc(f.ptsNs);
        frame->decodedPcNs = t1;
        frame->exposureUs = f.exposureUs;
        // Цвет: телефон знает точно (420f + матрица буфера камеры) — важнее VUI потока
        if (f.flags & kVideoFlagColorInfo) {
            frame->fullRange = (f.flags & kVideoFlagFullRange) != 0;
            frame->bt709 = (f.flags & kVideoFlagBT709) != 0;
        }
        frame->index = ++m_decodedIndex;

        m_decodeNsSum += (t1 - t0);
        m_latencyNsSum += (t1 - frame->pcPtsNs);
        ++m_videoDecoded;
        if (m_decoderName != decoder.name()) {
            std::lock_guard<std::mutex> lock(m_statsMutex);
            m_decoderName = decoder.name();
        }

        VideoFramePtr published = frame;
        {
            std::lock_guard<std::mutex> lock(m_latestMutex);
            m_latest = published;
        }
        if (m_onVideo) m_onVideo(published);
    }
}

// ---------------------------------------------------------------- stats

void StreamReceiver::updateStats()
{
    const int64_t now = pcNowNs();
    const int64_t elapsed = now - m_statsWindowStart;
    if (elapsed < 1'000'000'000LL) return;
    const double sec = double(elapsed) * 1e-9;
    m_statsWindowStart = now;

    const uint64_t bytes = m_bytesRx.exchange(0);
    const uint64_t vrx = m_videoRx.exchange(0);
    const uint64_t vdec = m_videoDecoded.exchange(0);
    const uint64_t imu = m_imuRx.exchange(0);
    const int64_t decNs = m_decodeNsSum.exchange(0);
    const int64_t latNs = m_latencyNsSum.exchange(0);

    bool connected = false;
    for (const auto& c : m_clients) connected |= (c.fd >= 0 && c.streaming);

    StreamStats s;
    s.clientConnected = connected;
    s.protocolV2 = m_protocolV2;
    s.videoFpsReceived = double(vrx) / sec;
    s.videoFpsDecoded = double(vdec) / sec;
    s.imuRateHz = double(imu) / sec;
    s.audioRateHz = double(m_audioSamplesRx.exchange(0)) / sec;
    s.eyeFps = double(m_eyeRx.exchange(0)) / sec;
    s.megabitsPerSecond = double(bytes) * 8.0 / 1e6 / sec;
    s.decodeMsAvg = vdec ? double(decNs) / double(vdec) * 1e-6 : 0;
    s.captureToDecodedMsAvg = vdec ? double(latNs) / double(vdec) * 1e-6 : 0;
    s.clockOffsetMs = double(m_clock.offsetNs()) * 1e-6;
    s.framesDroppedDecoder = m_droppedDecoder.load();
    {
        std::lock_guard<std::mutex> lock(m_statsMutex);
        s.decoderName = m_decoderName;
        m_stats = s;
    }

    if (m_config.verbose && connected) {
        std::cout << std::fixed << std::setprecision(1)
                  << "[SensorStream] video rx " << s.videoFpsReceived << " fps, decoded " << s.videoFpsDecoded
                  << " fps, IMU " << s.imuRateHz << " Hz, " << s.megabitsPerSecond << " Mbit/s, decode "
                  << s.decodeMsAvg << " ms, capture->decoded " << s.captureToDecodedMsAvg << " ms, dropped "
                  << s.framesDroppedDecoder << std::endl;
    }
}

} // namespace sensorstream
