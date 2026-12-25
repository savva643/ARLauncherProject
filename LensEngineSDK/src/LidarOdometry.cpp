#include "LidarOdometry.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <istream>
#include <ostream>

namespace LensEngine {

namespace {

using Pose = LidarOdometry::Pose;

Pose compose(const Pose& a, const Pose& b)
{
    Pose r;
    r.q = glm::normalize(a.q * b.q);
    r.t = a.q * b.t + a.t;
    return r;
}

Pose inverse(const Pose& a)
{
    Pose r;
    r.q = glm::conjugate(a.q);
    r.t = -(r.q * a.t);
    return r;
}

double angleOf(const glm::dquat& q)
{
    return 2.0 * std::acos(std::clamp(std::fabs(q.w), 0.0, 1.0));
}

glm::dquat expMap(const glm::dvec3& w)
{
    const double a = glm::length(w);
    if (a < 1e-12) return glm::normalize(glm::dquat(1, 0.5 * w.x, 0.5 * w.y, 0.5 * w.z));
    const glm::dvec3 axis = w / a;
    const double s = std::sin(0.5 * a);
    return glm::dquat(std::cos(0.5 * a), axis.x * s, axis.y * s, axis.z * s);
}

// Решение 6x6 H x = b (H симметричная положительно определённая) через Холецкого
bool solve6(double H[6][6], const double b[6], double x[6])
{
    double L[6][6] = {};
    for (int i = 0; i < 6; ++i) {
        for (int j = 0; j <= i; ++j) {
            double s = H[i][j];
            for (int k = 0; k < j; ++k) s -= L[i][k] * L[j][k];
            if (i == j) {
                if (s <= 1e-12) return false;
                L[i][i] = std::sqrt(s);
            } else {
                L[i][j] = s / L[j][j];
            }
        }
    }
    double y[6];
    for (int i = 0; i < 6; ++i) {
        double s = b[i];
        for (int k = 0; k < i; ++k) s -= L[i][k] * y[k];
        y[i] = s / L[i][i];
    }
    for (int i = 5; i >= 0; --i) {
        double s = y[i];
        for (int k = i + 1; k < 6; ++k) s -= L[k][i] * x[k];
        x[i] = s / L[i][i];
    }
    return true;
}

// Собственные значения и векторы симметричной 3x3 (циклический метод Якоби); векторы — в столбцах vec
void eigen3(const double A[3][3], double val[3], double vec[3][3])
{
    double a[3][3];
    for (int i = 0; i < 3; ++i)
        for (int j = 0; j < 3; ++j) {
            a[i][j] = A[i][j];
            vec[i][j] = i == j ? 1.0 : 0.0;
        }
    for (int sweep = 0; sweep < 8; ++sweep) {
        if (std::fabs(a[0][1]) + std::fabs(a[0][2]) + std::fabs(a[1][2]) < 1e-15) break;
        for (int p = 0; p < 2; ++p) {
            for (int q = p + 1; q < 3; ++q) {
                if (std::fabs(a[p][q]) < 1e-18) continue;
                const double theta = (a[q][q] - a[p][p]) / (2.0 * a[p][q]);
                const double t = (theta >= 0 ? 1.0 : -1.0) / (std::fabs(theta) + std::sqrt(theta * theta + 1.0));
                const double c = 1.0 / std::sqrt(t * t + 1.0), sn = t * c;
                for (int k = 0; k < 3; ++k) {
                    const double akp = a[k][p], akq = a[k][q];
                    a[k][p] = c * akp - sn * akq;
                    a[k][q] = sn * akp + c * akq;
                }
                for (int k = 0; k < 3; ++k) {
                    const double apk = a[p][k], aqk = a[q][k];
                    a[p][k] = c * apk - sn * aqk;
                    a[q][k] = sn * apk + c * aqk;
                }
                for (int k = 0; k < 3; ++k) {
                    const double vkp = vec[k][p], vkq = vec[k][q];
                    vec[k][p] = c * vkp - sn * vkq;
                    vec[k][q] = sn * vkp + c * vkq;
                }
            }
        }
    }
    for (int i = 0; i < 3; ++i) val[i] = a[i][i];
}

// Минимальное собственное значение симметричной 3x3 (аналитически)
double minEigen3(const double A[3][3])
{
    const double p1 = A[0][1] * A[0][1] + A[0][2] * A[0][2] + A[1][2] * A[1][2];
    if (p1 < 1e-18) return std::min({A[0][0], A[1][1], A[2][2]});
    const double q = (A[0][0] + A[1][1] + A[2][2]) / 3.0;
    const double p2 = (A[0][0] - q) * (A[0][0] - q) + (A[1][1] - q) * (A[1][1] - q) + (A[2][2] - q) * (A[2][2] - q) + 2.0 * p1;
    const double p = std::sqrt(p2 / 6.0);
    double B[3][3];
    for (int i = 0; i < 3; ++i)
        for (int j = 0; j < 3; ++j) B[i][j] = (A[i][j] - (i == j ? q : 0.0)) / p;
    const double detB = B[0][0] * (B[1][1] * B[2][2] - B[1][2] * B[2][1]) -
                        B[0][1] * (B[1][0] * B[2][2] - B[1][2] * B[2][0]) +
                        B[0][2] * (B[1][0] * B[2][1] - B[1][1] * B[2][0]);
    const double r = std::clamp(detB / 2.0, -1.0, 1.0);
    const double phi = std::acos(r) / 3.0;
    return q + 2.0 * p * std::cos(phi + 2.0 * 3.14159265358979323846 / 3.0);
}

} // namespace

namespace {

// Пороги ICP можно подстроить под конкретный iPhone без пересборки
double envDouble(const char* name, double def)
{
    const char* v = std::getenv(name);
    if (!v || !*v) return def;
    char* end = nullptr;
    const double x = std::strtod(v, &end);
    return end != v ? x : def;
}

} // namespace

LidarOdometry::LidarOdometry() : m_cfg(configFromEnv()) {}

LidarOdometry::LidarOdometry(const Config& cfg) : m_cfg(cfg) {}

LidarOdometry::Config LidarOdometry::configFromEnv()
{
    Config c;
    c.minInlierRatio = float(envDouble("ARL_ICP_MIN_INLIER_RATIO", c.minInlierRatio));
    c.maxRmse = float(envDouble("ARL_ICP_MAX_RMSE", c.maxRmse));
    c.minInliers = int(envDouble("ARL_ICP_MIN_INLIERS", c.minInliers));
    c.minValidInit = int(envDouble("ARL_ICP_MIN_POINTS", c.minValidInit));
    c.minValidIcp = int(envDouble("ARL_ICP_MIN_POINTS_ICP", c.minValidIcp));
    c.finalDist = float(envDouble("ARL_ICP_FINAL_DIST", c.finalDist));
    c.step = int(envDouble("ARL_ICP_STEP", c.step));
    c.transPrior = envDouble("ARL_ICP_TRANS_PRIOR", c.transPrior);
    c.maxAngleChangeDeg = envDouble("ARL_ICP_MAX_ANGLE_DEG", c.maxAngleChangeDeg);
    c.maxTranslationChange = envDouble("ARL_ICP_MAX_TRANS", c.maxTranslationChange);
    c.trimRatio = float(envDouble("ARL_ICP_TRIM", c.trimRatio));
    c.weakDirection = envDouble("ARL_ICP_WEAK", c.weakDirection);
    c.weakPriorGain = envDouble("ARL_ICP_WEAK_GAIN", c.weakPriorGain);
    c.minDepth = float(envDouble("ARL_ICP_MIN_DEPTH", c.minDepth));
    c.maskMoving = envDouble("ARL_ICP_MASK_MOVING", c.maskMoving ? 1.0 : 0.0) > 0.5;
    c.maskTolBase = float(envDouble("ARL_ICP_MASK_TOL", c.maskTolBase));
    c.maskTolRel = float(envDouble("ARL_ICP_MASK_TOL_REL", c.maskTolRel));
    return c;
}

// Сводка раз в 2 с: сколько кадров совпало, какие ошибка и доля точек. Если совпадений мало —
// позиция по LiDAR ненадёжна, и это видно сразу, без гадания по симптомам
void LidarOdometry::report(int64_t tNs, bool ok, double inlierRatio, double rmse, int valid, int keyframes)
{
    if (!m_reportedFirst) {
        m_reportedFirst = true;
        std::printf("[lidar] first depth map: %d points with normals (need %d to start), %d keyframes\n", valid, m_cfg.minValidInit,
                    keyframes);
    }
    ++m_statFrames;
    if (ok) {
        ++m_statOk;
        m_statInl += inlierRatio;
        m_statRmse += rmse;
    }
    m_statValid += valid;
    if (m_statT0 == 0) m_statT0 = tNs;
    if (tNs - m_statT0 < 2'000'000'000LL) return;

    const double ratio = m_statFrames > 0 ? double(m_statOk) / double(m_statFrames) : 0.0;
    const double inl = m_statOk > 0 ? m_statInl / m_statOk : 0.0;
    const double err = m_statOk > 0 ? m_statRmse / m_statOk : 0.0;
    const double pts = m_statFrames > 0 ? m_statValid / m_statFrames : 0.0;
    const auto envOn = [](const char* name) {
        const char* v = std::getenv(name);
        return v && *v && !(v[0] == '0' && v[1] == '\0');
    };
    const bool verbose = envOn("LIDAR_DEBUG") || envOn("ARL_LIDAR_STATS");
    if (verbose || ratio < 0.5) {
        std::printf("[lidar] %.0f%% of %d frames aligned: inliers %.2f, rmse %.1f mm, %.0f pts, %d keyframes, t=(%.2f %.2f %.2f)%s\n",
                    ratio * 100.0, m_statFrames, inl, err * 1000.0, pts, keyframes, m_pose.t.x, m_pose.t.y, m_pose.t.z,
                    ratio < 0.5 ? "  <-- position unreliable" : "");
        std::fflush(stdout);
    }
    m_statT0 = tNs;
    m_statFrames = 0;
    m_statOk = 0;
    m_statInl = 0.0;
    m_statRmse = 0.0;
    m_statValid = 0.0;
}

// Движущиеся предметы (руки, человек перед камерой) путают ICP: поза «уезжает» за ними. Сравниваем кадр
// с прошлым, повёрнутым по гироскопу: где глубина изменилась сильнее допуска — точка не статична, выкидываем
void LidarOdometry::maskDynamic(std::vector<float>& depth, int width, int height, float fx, float fy, float cx, float cy,
                                const glm::dquat& imuWorldFromCam)
{
    if (!m_havePrev || m_prevW != width || m_prevH != height || m_prevFx != fx || m_prevFy != fy) return;
    const glm::dmat3 R = glm::mat3_cast(glm::conjugate(m_prevImu) * imuWorldFromCam);   // текущая камера -> прошлая
    for (int v = 0; v < height; ++v) {
        for (int u = 0; u < width; ++u) {
            const float d = depth[size_t(v) * width + u];
            if (!(d > 0.05f) || !std::isfinite(d)) continue;
            const glm::dvec3 p = R * glm::dvec3((u - cx) / fx * d, (v - cy) / fy * d, d);
            if (p.z < 0.05) continue;
            const int up = int(std::lround(m_prevFx * p.x / p.z + m_prevCx));
            const int vp = int(std::lround(m_prevFy * p.y / p.z + m_prevCy));
            if (up < 0 || vp < 0 || up >= width || vp >= height) continue;
            const float dp = m_prevDepth[size_t(vp) * width + up];
            if (!(dp > 0.05f) || !std::isfinite(dp)) continue;   // в прошлом кадре тут ничего не было — не знаем
            if (std::fabs(dp - float(p.z)) > m_cfg.maskTolBase + m_cfg.maskTolRel * float(p.z)) {
                depth[size_t(v) * width + u] = 0.0f;
            }
        }
    }
}

void LidarOdometry::reset()
{
    m_havePrev = false;
    m_keyframes.clear();
    m_current = -1;
    m_nextId = 0;
    m_havePose = false;
    m_pose = Pose{};
    m_velocity = glm::dvec3(0.0);
    m_lastT = 0;
    m_failures = 0;
    m_floorValid = false;
}

void LidarOdometry::buildFrame(const float* depth, int width, int height, float fx, float fy, float cx, float cy,
                               Frame& out) const
{
    const int step = std::max(1, m_cfg.step);
    out.w = width / step;
    out.h = height / step;
    out.fx = fx / step;
    out.fy = fy / step;
    out.cx = cx / step;
    out.cy = cy / step;
    out.v.assign(size_t(out.w) * out.h, glm::vec3(0.0f));
    out.n.assign(out.v.size(), glm::vec3(0.0f));
    out.valid = 0;

    for (int v = 0; v < out.h; ++v) {
        for (int u = 0; u < out.w; ++u) {
            const int su = u * step, sv = v * step;
            const float d = depth[size_t(sv) * width + su];
            if (!std::isfinite(d) || d < m_cfg.minDepth || d > m_cfg.maxDepth) continue;
            out.v[size_t(v) * out.w + u] = glm::vec3((su - cx) / fx * d, (sv - cy) / fy * d, d);
        }
    }
    computeNormals(out);
}

void LidarOdometry::computeNormals(Frame& out)
{
    out.n.assign(out.v.size(), glm::vec3(0.0f));
    out.valid = 0;
    for (int v = 1; v < out.h - 1; ++v) {
        for (int u = 1; u < out.w - 1; ++u) {
            const size_t i = size_t(v) * out.w + u;
            const glm::vec3& p = out.v[i];
            if (p.z <= 0.0f) continue;
            const glm::vec3& l = out.v[i - 1];
            const glm::vec3& r = out.v[i + 1];
            const glm::vec3& t = out.v[i - out.w];
            const glm::vec3& b = out.v[i + out.w];
            if (l.z <= 0.0f || r.z <= 0.0f || t.z <= 0.0f || b.z <= 0.0f) continue;
            // На краях предметов глубина прыгает — там нормали нет
            const float jump = 0.04f + 0.04f * p.z;
            if (std::fabs(r.z - l.z) > jump || std::fabs(b.z - t.z) > jump) continue;
            glm::vec3 n = glm::cross(r - l, b - t);
            const float len = glm::length(n);
            if (len < 1e-9f) continue;
            n /= len;
            if (glm::dot(n, p) > 0.0f) n = -n;   // к камере
            out.n[i] = n;
            ++out.valid;
        }
    }
}

LidarOdometry::IcpResult LidarOdometry::align(const Frame& src, const Keyframe& key, const Pose& keyFromCamInit,
                                              const AlignParams* params) const
{
    const AlignParams defaults{m_cfg.maxPointDist, m_cfg.iterations, 1.0, 1.0, m_cfg.maxAngleChangeDeg, m_cfg.minInlierRatio,
                               m_cfg.maxTranslationChange, true};
    const AlignParams& P = params ? *params : defaults;
    IcpResult res;
    Pose T = keyFromCamInit;
    glm::dvec3 omegaAcc(0.0);
    const Frame& kf = key.frame;
    const int iters = std::max(2, P.iterations);
    int inliers = 0;
    double sse = 0.0;
    bool degenerate = false;

    struct Corr {
        double r;
        double J[6];
    };
    std::vector<Corr> corrs;

    for (int it = 0; it < iters; ++it) {
        const double maxD = P.startDist + (m_cfg.finalDist - P.startDist) * double(it) / double(iters - 1);
        const double maxD2 = maxD * maxD;
        const glm::dmat3 R = glm::mat3_cast(T.q);
        double H[6][6] = {};
        double g[6] = {};
        sse = 0.0;
        corrs.clear();

        for (size_t i = 0; i < src.v.size(); ++i) {
            const glm::vec3& ns = src.n[i];
            if (ns.x == 0.0f && ns.y == 0.0f && ns.z == 0.0f) continue;
            const glm::dvec3 q = R * glm::dvec3(src.v[i]) + T.t;
            if (q.z < m_cfg.minDepth) continue;
            const int u = int(std::lround(kf.fx * q.x / q.z + kf.cx));
            const int v = int(std::lround(kf.fy * q.y / q.z + kf.cy));
            if (u < 1 || v < 1 || u >= kf.w - 1 || v >= kf.h - 1) continue;
            const size_t k = size_t(v) * kf.w + u;
            const glm::vec3& nkf = kf.n[k];
            if (nkf.x == 0.0f && nkf.y == 0.0f && nkf.z == 0.0f) continue;
            const glm::dvec3 vk(kf.v[k]);
            const glm::dvec3 nk(nkf);
            const glm::dvec3 d = q - vk;
            if (glm::dot(d, d) > maxD2) continue;
            if (glm::dot(R * glm::dvec3(ns), nk) < m_cfg.minNormalDot) continue;

            Corr c;
            c.r = glm::dot(nk, d);
            const glm::dvec3 jr = glm::cross(q, nk);
            c.J[0] = jr.x;
            c.J[1] = jr.y;
            c.J[2] = jr.z;
            c.J[3] = nk.x;
            c.J[4] = nk.y;
            c.J[5] = nk.z;
            corrs.push_back(c);
        }
        if (int(corrs.size()) < m_cfg.minInliers) return res;

        // Оставляем лучшую долю соответствий: движущиеся предметы и выбросы LiDAR не тянут позу за собой
        const size_t keep = std::max<size_t>(size_t(m_cfg.minInliers), size_t(double(corrs.size()) * m_cfg.trimRatio));
        if (keep < corrs.size()) {
            std::nth_element(corrs.begin(), corrs.begin() + std::ptrdiff_t(keep), corrs.end(),
                             [](const Corr& a, const Corr& b) { return std::fabs(a.r) < std::fabs(b.r); });
            corrs.resize(keep);
        }
        inliers = int(corrs.size());
        for (const Corr& c : corrs) {
            const double huber = 0.02;
            const double w = std::fabs(c.r) < huber ? 1.0 : huber / std::fabs(c.r);
            for (int a = 0; a < 6; ++a) {
                g[a] += w * c.J[a] * c.r;
                for (int b = 0; b <= a; ++b) H[a][b] += w * c.J[a] * c.J[b];
            }
            sse += c.r * c.r;
        }
        for (int a = 0; a < 6; ++a)
            for (int b = a + 1; b < 6; ++b) H[a][b] = H[b][a];

        const glm::dvec3 dt = T.t - keyFromCamInit.t;

        // Направления смещения, которых геометрия почти не видит (стена во весь кадр, дальняя комната):
        // там шум ICP уезжает на метры. Добавляем приор только вдоль них — к предсказанию по IMU/скорости.
        const double Htt[3][3] = {{H[3][3], H[3][4], H[3][5]}, {H[4][3], H[4][4], H[4][5]}, {H[5][3], H[5][4], H[5][5]}};
        double ev[3], evec[3][3];
        eigen3(Htt, ev, evec);
        const double weakLimit = m_cfg.weakDirection * inliers;
        degenerate = false;
        for (int i = 0; i < 3; ++i) {
            if (ev[i] >= weakLimit) continue;
            degenerate = true;
            if (!P.pinWeak) continue;   // при поиске знакомого места позу и так не знаем — не прижимаем
            const double extra = (weakLimit - ev[i]) * m_cfg.weakPriorGain;
            const double along = dt.x * evec[0][i] + dt.y * evec[1][i] + dt.z * evec[2][i];
            for (int a = 0; a < 3; ++a) {
                g[a + 3] += extra * along * evec[a][i];
                for (int b = 0; b < 3; ++b) H[a + 3][b + 3] += extra * evec[a][i] * evec[b][i];
            }
        }

        // Обычные приоры: поворот — к IMU, смещение — к предсказанию (в хорошо видимых направлениях решает геометрия)
        const double lr = m_cfg.rotPrior * P.rotPriorScale * inliers;
        const double lt = m_cfg.transPrior * P.transPriorScale * inliers;
        for (int a = 0; a < 3; ++a) {
            H[a][a] += lr;
            g[a] += lr * omegaAcc[a];
            H[a + 3][a + 3] += lt;
            g[a + 3] += lt * dt[a];
        }
        double b[6], x[6];
        for (int a = 0; a < 6; ++a) b[a] = -g[a];
        if (!solve6(H, b, x)) return res;

        const glm::dvec3 w(x[0], x[1], x[2]);
        const glm::dvec3 t(x[3], x[4], x[5]);
        const glm::dquat dq = expMap(w);
        T.q = glm::normalize(dq * T.q);
        T.t = dq * T.t + t;
        omegaAcc += w;
        if (glm::length(w) < 1e-5 && glm::length(t) < 1e-5) break;
    }

    res.keyFromCam = T;
    res.rmse = std::sqrt(sse / std::max(1, inliers));
    res.inlierRatio = src.valid > 0 ? double(inliers) / src.valid : 0.0;
    res.degenerate = degenerate;
    res.ok = res.inlierRatio >= P.minInlierRatio && res.rmse <= m_cfg.maxRmse &&
             angleOf(glm::conjugate(keyFromCamInit.q) * T.q) < glm::radians(P.maxAngleChangeDeg) &&
             glm::length(T.t - keyFromCamInit.t) <= P.maxTranslationChange;
    return res;
}

int LidarOdometry::findKeyframeNear(const Pose& pose, int exclude) const
{
    const glm::dvec3 axis = pose.q * glm::dvec3(0, 0, 1);
    int best = -1;
    double bestScore = 1e9;
    for (int i = 0; i < int(m_keyframes.size()); ++i) {
        if (i == exclude) continue;
        const Pose& kp = m_keyframes[size_t(i)].pose;
        const double dist = glm::length(kp.t - pose.t);
        const double ang = std::acos(std::clamp(glm::dot(axis, kp.q * glm::dvec3(0, 0, 1)), -1.0, 1.0));
        if (dist > m_cfg.keyframeDist * 1.2 || ang > glm::radians(double(m_cfg.keyframeAngleDeg)) * 1.2) continue;
        const double score = dist + 0.3 * ang;
        if (score < bestScore) {
            bestScore = score;
            best = i;
        }
    }
    return best;
}

void LidarOdometry::updateFloor(const Frame& f, const Pose& pose)
{
    // Пол: самая низкая горизонтальная поверхность хотя бы в 30 см под камерой
    constexpr double kBin = 0.03;
    constexpr int kBins = 100;   // 3 м вниз
    int hist[kBins] = {};
    double sum[kBins] = {};
    const glm::dmat3 R = glm::mat3_cast(pose.q);
    const double top = pose.t.z - 0.3;
    int horizontal = 0;
    for (size_t i = 0; i < f.v.size(); ++i) {
        const glm::vec3& n = f.n[i];
        if (n.x == 0.0f && n.y == 0.0f && n.z == 0.0f) continue;
        if ((R * glm::dvec3(n)).z < 0.9) continue;
        const double z = (R * glm::dvec3(f.v[i]) + pose.t).z;
        const int bin = int((top - z) / kBin);
        if (bin < 0 || bin >= kBins) continue;
        ++hist[bin];
        sum[bin] += z;
        ++horizontal;
    }
    const int need = std::max(40, f.valid / 50);
    for (int b = kBins - 1; b >= 0; --b) {
        const int c = hist[b] + (b > 0 ? hist[b - 1] : 0) + (b + 1 < kBins ? hist[b + 1] : 0);
        if (c < need) continue;
        const double s = sum[b] + (b > 0 ? sum[b - 1] : 0) + (b + 1 < kBins ? sum[b + 1] : 0);
        const double z = s / c;
        if (!m_floorValid || std::fabs(z - m_floorZ) > 0.3) m_floorZ = z;
        else m_floorZ += 0.2 * (z - m_floorZ);
        m_floorValid = true;
        return;
    }
    (void)horizontal;
}

LidarOdometry::Result LidarOdometry::process(int64_t tNs, const float* depth, int width, int height,
                                            float fx, float fy, float cx, float cy, const glm::dquat& imuWorldFromCam,
                                            const glm::dvec3* imuDelta, bool still)
{
    Result out;
    out.tNs = tNs;
    if (!depth || width < 16 || height < 16 || fx <= 0.0f || fy <= 0.0f) return out;

    std::vector<float> masked;
    const float* src = depth;
    if (m_cfg.maskMoving) {
        masked.assign(depth, depth + size_t(width) * size_t(height));
        maskDynamic(masked, width, height, fx, fy, cx, cy, imuWorldFromCam);
        src = masked.data();
    }
    m_prevDepth.assign(depth, depth + size_t(width) * size_t(height));
    m_prevW = width;
    m_prevH = height;
    m_prevFx = fx;
    m_prevFy = fy;
    m_prevCx = cx;
    m_prevCy = cy;
    m_prevImu = imuWorldFromCam;
    m_havePrev = true;

    Frame cur;
    buildFrame(src, width, height, fx, fy, cx, cy, cur);
    out.validPoints = cur.valid;

    if (!m_havePose) {
        if (cur.valid < m_cfg.minValidInit) {
            report(tNs, false, 0.0, 0.0, cur.valid, 0);
            return out;
        }
        // Первая карта: мир задаёт IMU (гравитация — Z, рысканье — как у трекера головы), позиция 0
        m_pose.q = imuWorldFromCam;
        m_pose.t = glm::dvec3(0.0);
        m_keyframes.push_back({m_nextId++, m_pose, std::move(cur)});
        m_current = 0;
        m_havePose = true;
        m_lastImu = imuWorldFromCam;
        m_lastT = tNs;
        out.ok = true;
        out.pose = m_pose;
        out.newKeyframe = true;
        out.keyframes = 1;
        updateFloor(m_keyframes.back().frame, m_pose);
        out.hasFloor = m_floorValid;
        out.floorZ = m_floorZ;
        return out;
    }

    const double dt = std::clamp(double(tNs - m_lastT) * 1e-9, 0.0, 0.2);
    // Предсказание: поворот — гироскоп (относительный, без накопленного дрейфа), смещение — постоянная скорость
    Pose pred;
    if (still) {
        // IMU: телефон стоял. Тремор не копируем, скорость обнуляем — иначе шум ICP уезжает на метры
        pred.q = m_pose.q;
        pred.t = m_pose.t;
        m_velocity = glm::dvec3(0.0);
    } else {
        pred.q = glm::normalize(m_pose.q * (glm::conjugate(m_lastImu) * imuWorldFromCam));
        pred.t = m_pose.t + (imuDelta ? *imuDelta : m_velocity * dt);
    }
    m_lastImu = imuWorldFromCam;
    m_lastT = tNs;

    IcpResult icp;
    int keyIndex = m_current;
    if (cur.valid >= m_cfg.minValidIcp) {
        const Keyframe& key = m_keyframes[size_t(m_current)];
        icp = align(cur, key, compose(inverse(key.pose), pred));
        if (!icp.ok) {
            // Потеряли текущий ключевой кадр (резкое движение, закрыли датчик) — пробуем соседний по карте
            const int j = findKeyframeNear(pred, m_current);
            if (j >= 0) {
                const Keyframe& alt = m_keyframes[size_t(j)];
                IcpResult r = align(cur, alt, compose(inverse(alt.pose), pred));
                if (r.ok) {
                    icp = r;
                    keyIndex = j;
                    out.revisit = true;
                }
            }
        }
    }

    if (icp.ok && still) {
        // Телефон стоял, а ICP «нашёл» движение — на дальней плоской сцене это шум, а не правда
        const Pose pose = compose(m_keyframes[size_t(keyIndex)].pose, icp.keyFromCam);
        if (glm::length(pose.t - pred.t) > 0.015 || angleOf(glm::conjugate(pred.q) * pose.q) > glm::radians(0.7)) {
            icp.ok = false;
        }
    }

    if (icp.ok) {
        const Pose pose = compose(m_keyframes[size_t(keyIndex)].pose, icp.keyFromCam);
        if (dt > 1e-3 && !still) {
            glm::dvec3 v = (pose.t - m_pose.t) / dt;
            const double speed = glm::length(v);
            if (speed > 3.0) v *= 3.0 / speed;
            m_velocity = glm::mix(m_velocity, v, 0.5);
        }
        m_pose = pose;
        m_current = keyIndex;
        m_failures = 0;
        out.ok = true;
        out.rmse = icp.rmse;
        out.inlierRatio = icp.inlierRatio;
        out.degenerate = icp.degenerate;

        // Ушли от ключевого кадра: сначала ищем знакомое место на карте, иначе — новый ключевой кадр
        const Pose rel = compose(inverse(m_keyframes[size_t(m_current)].pose), m_pose);
        if (glm::length(rel.t) > m_cfg.keyframeDist || angleOf(rel.q) > glm::radians(double(m_cfg.keyframeAngleDeg)) ||
            icp.inlierRatio < 0.5) {
            bool switched = false;
            const int j = findKeyframeNear(m_pose, m_current);
            if (j >= 0) {
                const Keyframe& alt = m_keyframes[size_t(j)];
                IcpResult r = align(cur, alt, compose(inverse(alt.pose), m_pose));
                if (r.ok && r.inlierRatio >= 0.5) {
                    out.revisit = alt.id < m_keyframes[size_t(m_current)].id - 1;
                    m_current = j;
                    m_pose = compose(alt.pose, r.keyFromCam);
                    switched = true;
                }
            }
            if (!switched) {
                m_keyframes.push_back({m_nextId++, m_pose, cur});
                m_current = int(m_keyframes.size()) - 1;
                out.newKeyframe = true;
                if (m_keyframes.size() > m_cfg.maxKeyframes) {
                    m_keyframes.pop_front();
                    --m_current;
                }
            }
        }
        updateFloor(cur, m_pose);
    } else {
        // Нет совмещения: поворот по IMU, позиция почти стоит (скорость гасится)
        m_pose = pred;
        m_velocity *= 0.5;
        if (++m_failures > 45) {
            // ~1.5 с без совмещения — начинаем новый участок карты с последней позы
            m_keyframes.push_back({m_nextId++, m_pose, cur});
            m_current = int(m_keyframes.size()) - 1;
            m_failures = 0;
            out.newKeyframe = true;
            if (m_keyframes.size() > m_cfg.maxKeyframes) {
                m_keyframes.pop_front();
                --m_current;
            }
        }
    }

    const char* dbg = std::getenv("LIDAR_DEBUG");
    if (dbg && dbg[0] != '0' && (dbg[0] == '2' || out.revisit || out.newKeyframe || !out.ok || out.degenerate))
        std::printf("[lidar %.2f] ok=%d rev=%d new=%d deg=%d rmse=%.4f inl=%.2f kf=%d t=(%.3f %.3f %.3f)\n", tNs * 1e-9, out.ok,
                    out.revisit, out.newKeyframe, out.degenerate, out.rmse, out.inlierRatio, m_keyframes[size_t(m_current)].id,
                    m_pose.t.x, m_pose.t.y, m_pose.t.z);
    report(tNs, out.ok, out.inlierRatio, out.rmse, cur.valid, int(m_keyframes.size()));
    out.pose = m_pose;
    out.keyframes = int(m_keyframes.size());
    out.hasFloor = m_floorValid;
    out.floorZ = m_floorZ;
    return out;
}

// ---------------- Карта мира ----------------

namespace {
template <typename T>
void put(std::ostream& o, const T& v) { o.write(reinterpret_cast<const char*>(&v), sizeof(T)); }
template <typename T>
bool get(std::istream& i, T& v) { i.read(reinterpret_cast<char*>(&v), sizeof(T)); return bool(i); }
} // namespace

void LidarOdometry::save(std::ostream& out) const
{
    put(out, uint32_t(0x4F44494C));   // LIDO
    put(out, uint32_t(m_keyframes.size()));
    for (const auto& kf : m_keyframes) {
        put(out, int32_t(kf.id));
        put(out, kf.pose.q.w); put(out, kf.pose.q.x); put(out, kf.pose.q.y); put(out, kf.pose.q.z);
        put(out, kf.pose.t.x); put(out, kf.pose.t.y); put(out, kf.pose.t.z);
        const Frame& f = kf.frame;
        put(out, int32_t(f.w)); put(out, int32_t(f.h));
        put(out, f.fx); put(out, f.fy); put(out, f.cx); put(out, f.cy);
        // глубина в мм (точки восстанавливаются по интринсикам)
        std::vector<uint16_t> mm(f.v.size());
        for (size_t i = 0; i < f.v.size(); ++i) mm[i] = uint16_t(std::clamp(f.v[i].z * 1000.0f + 0.5f, 0.0f, 65535.0f));
        out.write(reinterpret_cast<const char*>(mm.data()), std::streamsize(mm.size() * 2));
    }
    put(out, uint8_t(m_floorValid));
    put(out, m_floorZ);
}

bool LidarOdometry::load(std::istream& in)
{
    uint32_t magic = 0, count = 0;
    if (!get(in, magic) || magic != 0x4F44494C || !get(in, count) || count > 100000) return false;
    std::deque<Keyframe> kfs;
    int maxId = 0;
    for (uint32_t k = 0; k < count; ++k) {
        Keyframe kf;
        int32_t id = 0, w = 0, h = 0;
        if (!get(in, id)) return false;
        get(in, kf.pose.q.w); get(in, kf.pose.q.x); get(in, kf.pose.q.y); get(in, kf.pose.q.z);
        get(in, kf.pose.t.x); get(in, kf.pose.t.y); get(in, kf.pose.t.z);
        get(in, w); get(in, h);
        Frame& f = kf.frame;
        get(in, f.fx); get(in, f.fy); get(in, f.cx); get(in, f.cy);
        if (!in || w <= 0 || h <= 0 || w * h > 1 << 22) return false;
        f.w = w;
        f.h = h;
        std::vector<uint16_t> mm(size_t(w) * h);
        in.read(reinterpret_cast<char*>(mm.data()), std::streamsize(mm.size() * 2));
        if (!in) return false;
        f.v.assign(mm.size(), glm::vec3(0.0f));
        for (int v = 0; v < h; ++v)
            for (int u = 0; u < w; ++u) {
                const float d = mm[size_t(v) * w + u] * 0.001f;
                if (d <= 0.0f) continue;
                f.v[size_t(v) * w + u] = glm::vec3((u - f.cx) / f.fx * d, (v - f.cy) / f.fy * d, d);
            }
        computeNormals(f);
        kf.id = id;
        maxId = std::max(maxId, int(id));
        kfs.push_back(std::move(kf));
    }
    uint8_t floorValid = 0;
    double floorZ = 0.0;
    get(in, floorValid);
    get(in, floorZ);
    reset();
    m_keyframes = std::move(kfs);
    m_nextId = maxId + 1;
    m_current = m_keyframes.empty() ? -1 : 0;
    m_havePose = false;
    m_floorValid = floorValid != 0;
    m_floorZ = floorZ;
    return true;
}

bool LidarOdometry::relocalize(const float* depth, int width, int height, float fx, float fy, float cx, float cy,
                               const glm::dquat& imuWorldFromCam, Pose& worldFromCam, double& quality, int budget,
                               int& cursor) const
{
    if (m_keyframes.empty() || !depth) return false;
    Frame cur;
    buildFrame(depth, width, height, fx, fy, cx, cy, cur);
    if (cur.valid < 500) return false;

    constexpr int kYaws = 18;   // через 20°
    // Широкое окно ассоциации, слабый приор поворота (рысканье неизвестно), строже по качеству
    const AlignParams P{0.6f, 30, 0.05, 0.1, 25.0, 0.55, 0.6, false};
    const int total = int(m_keyframes.size()) * kYaws;
    double best = 0.0;
    for (int n = 0; n < budget && n < total; ++n) {
        const int c = cursor++ % total;
        const Keyframe& kf = m_keyframes[size_t(c / kYaws)];
        const double yaw = (c % kYaws) * (2.0 * 3.14159265358979323846 / kYaws);
        Pose init;
        init.q = glm::normalize(glm::angleAxis(yaw, glm::dvec3(0, 0, 1)) * imuWorldFromCam);
        init.t = kf.pose.t;
        const IcpResult r = align(cur, kf, compose(inverse(kf.pose), init), &P);
        if (!r.ok || r.rmse > 0.02) continue;
        const double q = r.inlierRatio - 5.0 * r.rmse;
        if (q > best) {
            best = q;
            worldFromCam = compose(kf.pose, r.keyFromCam);
        }
    }
    quality = best;
    return best > 0.0;
}

void LidarOdometry::transform(const Pose& T)
{
    for (auto& kf : m_keyframes) kf.pose = compose(T, kf.pose);
    m_pose = compose(T, m_pose);
    m_velocity = T.q * m_velocity;
    // пол остаётся горизонтальным: T — поворот вокруг вертикали + сдвиг
    m_floorZ += T.t.z;
}

void LidarOdometry::appendKeyframes(const LidarOdometry& other)
{
    for (const auto& kf : other.m_keyframes) {
        Keyframe copy = kf;
        copy.id = m_nextId++;
        m_keyframes.push_front(std::move(copy));   // старые — в начало (вытесняются первыми при переполнении)
        if (m_current >= 0) ++m_current;
    }
    while (m_keyframes.size() > m_cfg.maxKeyframes) {
        m_keyframes.pop_front();
        if (m_current > 0) --m_current;
    }
    if (m_current < 0 && !m_keyframes.empty()) m_current = int(m_keyframes.size()) - 1;
    if (!m_floorValid && other.m_floorValid) {
        m_floorValid = true;
        m_floorZ = other.m_floorZ;
    }
}

} // namespace LensEngine
