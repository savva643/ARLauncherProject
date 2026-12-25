#ifndef APPLICATION_H
#define APPLICATION_H

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include <glm/glm.hpp>
#include <glm/gtx/quaternion.hpp>

#include "SensorRecorder.h"

// Forward declarations
struct GLFWwindow;

namespace LensEngine {
    class LensEngineAPI;
    class TrackingSession;
    class EnvironmentProbe;
    class MarkerTracker;
    class HandTrackingProvider;
    class EyeTracker;
}

namespace sensorstream {
    class StreamReceiver;
    class ReturnEncoder;
    struct DisplayRequest;
    struct ReturnAck;
    struct DepthFrame;
    struct VideoFrame;
    struct EyeImage;
    struct AudioChunk;
}

class Button;
class Text;
class Renderer;
class Scene;
class UIRenderer;
class ARLauncherAPI;
class FontRenderer;
class LiDARVisualizer;
class AudioEngine;
class WavWriter;

/**
 * @brief Главный класс приложения ARLauncher (GlaskiOS)
 *
 * Конвейер кадра (Vulkan):
 *   iPhone → SensorStream (сеть/декод в своих потоках) → LensEngine::TrackingSession (IMU 100 Гц)
 *   → beginFrame: ожидание слота GPU + acquire → LATE LATCH: поза предсказывается на момент показа,
 *     свежий видеокадр загружается и репроецируется под эту позу → 3D-сцена → present
 */
class Application {
public:
    Application();
    ~Application();

    bool initialize(int argc, char* argv[]);
    void run();
    void shutdown();

    // Получение компонентов
    GLFWwindow* getWindow() const { return m_window; }
    Renderer* getRenderer() const { return m_renderer.get(); }
    Scene* getScene() const { return m_scene.get(); }
    UIRenderer* getUIRenderer() const { return m_uiRenderer.get(); }

    // Статус
    bool isRunning() const { return m_running; }
    void requestExit() { m_running = false; }
    void setStopFlag(const std::atomic<bool>* flag) { m_stopFlag = flag; }

private:
    bool initializeWindow();
    bool initializeRenderer();
    bool initializeScene();
    bool initializeUI();
    bool initializeLensEngine();
    bool initializeSensorStream();

    void update(float deltaTime);
    void render();
    void latchFrame();          // вызывается рендером после acquire, до render pass
    void updateSplash();
    void printStats();
    void depthWorker();

    // GLFW callbacks
    static void onWindowClose(GLFWwindow* window);
    static void onWindowResize(GLFWwindow* window, int width, int height);
    static void onKeyPress(GLFWwindow* window, int key, int scancode, int action, int mods);
    static void onMouseMove(GLFWwindow* window, double x, double y);
    static void onMouseButton(GLFWwindow* window, int button, int action, int mods);

    GLFWwindow* m_window;
    std::unique_ptr<Renderer> m_renderer;
    std::unique_ptr<Scene> m_scene;
    std::unique_ptr<UIRenderer> m_uiRenderer;
    std::unique_ptr<ARLauncherAPI> m_launcherAPI;
    std::unique_ptr<LensEngine::LensEngineAPI> m_lensEngine;
    std::unique_ptr<FontRenderer> m_fontRenderer;
    std::unique_ptr<LiDARVisualizer> m_lidarVisualizer;

    // Новый конвейер сенсоров
    std::unique_ptr<sensorstream::StreamReceiver> m_stream;
    std::unique_ptr<LensEngine::TrackingSession> m_tracking;
    std::unique_ptr<LensEngine::EnvironmentProbe> m_envProbe;   // свет и отражения по видео
    std::unique_ptr<LensEngine::MarkerTracker> m_markers;      // метки ArUco -> якоря в мире
    std::vector<uint8_t> m_envTexture;
    bool m_markersEnabled = true;     // ARL_MARKERS
    // Зрение (свет комнаты, метки) — отдельный поток, ~10 Гц: декодер видео не ждёт
    std::thread m_visionThread;
    std::mutex m_visionMutex;
    std::condition_variable m_visionCv;
    std::shared_ptr<const sensorstream::VideoFrame> m_visionFrame;
    std::atomic<bool> m_visionRunning{false};
    std::atomic<int> m_markersInView{0};
    void visionWorker();

    // Пространственный звук (OpenAL HRTF): источники на объектах сцены, глушатся реальными стенами (LiDAR)
    std::unique_ptr<AudioEngine> m_audio;
    struct AudioSource {
        int sourceId = -1;
        size_t objectIndex = 0;
        float occlusion = 0.0f;
    };
    std::vector<AudioSource> m_audioSources;
    void initializeAudio();
    void updateAudio();
    float lidarOcclusion(const glm::vec3& worldPos);   // 1 — реальная поверхность ближе точки, 0 — нет, -1 — не видно

    // ---- Пространство (ApplicationSpatial.cpp): руки и ввод, меш комнаты, плоскости, карта мира
    std::unique_ptr<LensEngine::HandTrackingProvider> m_handsProvider;
    std::atomic<int64_t> m_handsPcNs{0};      // когда руки последний раз посчитаны
    bool m_handsEnabled = true;               // ARL_HANDS
    bool m_showRoom = false;                  // V — меш комнаты и плоскости
    std::string m_worldMapPath;               // ARL_WORLD_MAP; пусто — без сохранения
    uint32_t m_roomMeshIds[6] = {};           // по классам поверхности
    uint32_t m_planeMeshId = 0;
    uint64_t m_roomVersionShown = 0;
    struct PlaneView {
        glm::mat4 transform;
        glm::vec4 color;
    };
    std::vector<PlaneView> m_planeViews;
    int m_lastMapState = 0;
    // Щипок: взять и перенести объект (как в visionOS: смотришь/указываешь + щипок)
    struct Grab {
        bool active = false;
        bool rightHand = false;
        size_t object = 0;
        glm::vec3 objectStart{0.0f};
        glm::vec3 handStart{0.0f};
        float gain = 1.0f;
    } m_grab;
    bool m_prevPinch[2] = {false, false};
    int m_hoverObject = -1;
    // Взгляд (EyeTracker или голова) — для «смотришь + щипок»
    bool m_gazeValid = false;
    bool m_gazeFromEyes = false;
    glm::vec3 m_gazeOrigin{0.0f};
    glm::vec3 m_gazeDirection{0.0f, 0.0f, -1.0f};
    // ---- Модули шлема: айтрекинг (ИК-камеры глаз) и микрофон — пакеты EYE / AUDIO протокола v2
    std::unique_ptr<LensEngine::EyeTracker> m_eyes;
    std::atomic<int64_t> m_eyePcNs{0};
    std::string m_eyeCalibPath;
    struct EyeCalibration {
        bool active = false;
        int index = 0;
        std::chrono::steady_clock::time_point start;
    } m_eyeCalib;
    std::mutex m_micMutex;
    std::unique_ptr<WavWriter> m_micWav;
    std::atomic<bool> m_micRecording{false};
    std::atomic<float> m_micLevelDb{-90.0f};
    std::atomic<int64_t> m_micPcNs{0};
    std::atomic<int> m_micRate{0};
    bool m_micMonitor = false;                // ARL_MIC_MONITOR / F7 — микрофон в наушники
    void handleEyeImage(const sensorstream::EyeImage& e);
    void handleMicAudio(const sensorstream::AudioChunk& a);
    void startEyeCalibration();
    void updateEyeCalibration();
    void toggleMicRecording();
    static const glm::vec2* eyeCalibrationTargets(int& count);
    void initializeSpatial();
    void shutdownSpatial();
    void updateSpatial();
    void updateRoomMesh();
    void updateInteraction();
    /// Руки, луч, меш комнаты, плоскости: colors — sRGB+альфа, params — metallic, roughness, запас окклюзии, тень (1/0)
    void appendSpatialDraws(std::vector<glm::mat4>& transforms, std::vector<uint32_t>& meshIds,
                            std::vector<glm::vec4>& colors, std::vector<glm::vec4>& params);

    // ---- Обратный поток (ApplicationReturn.cpp): картинка лаунчера на экран телефона
    //      моно / стерео / стерео + линзы; телефон доворачивает кадр своим гироскопом
    struct ReturnState;
    std::unique_ptr<ReturnState> m_return;
    std::unique_ptr<sensorstream::ReturnEncoder> m_returnEncoder;
    void initializeReturn();
    void shutdownReturn();
    void updateReturn();                 // главный поток: включение/выключение режима
    bool returnActive() const;
    bool returnLocalCamera() const;
    bool returnHidesHud() const;
    /// latchFrame: FOV глаза для телефона (tan половины угла) и упреждение предсказания
    bool returnEyeFov(float& tanX, float& tanY, double& leadMs) const;
    void returnLatched(int64_t displayPhoneNs, int64_t cameraPhoneNs, float tanX, float tanY);
    void handleReturnAck(const sensorstream::ReturnAck& ack);
    std::string returnStatusText() const;

    bool m_running;
    const std::atomic<bool>* m_stopFlag = nullptr;
    std::chrono::steady_clock::time_point m_lastAutosave = std::chrono::steady_clock::now();
    std::thread m_saveThread;
    bool m_initialized;

    int m_windowWidth;
    int m_windowHeight;

    // Дисплей
    double m_refreshHz = 60.0;
    double m_predictLeadMs = -1.0;     // <0 — авто по частоте и present mode
    float m_eyeHFovDeg = 0.0f;         // 0 — как у камеры iPhone
    bool m_reprojection = true;        // P — сравнить с/без репроекции
    bool m_prediction = true;          // O — сравнить с/без предсказания
    bool m_stereo = false;             // ARL_STEREO=1 — side-by-side для дисплея шлема
    float m_ipdMeters = 0.063f;        // ARL_IPD_MM

    // Результат late latching (заполняется в latchFrame, используется в render)
    int m_eyeCount = 1;
    glm::mat4 m_viewMatrix[2] = {glm::mat4(1.0f), glm::mat4(1.0f)};
    glm::mat4 m_projMatrix[2] = {glm::mat4(1.0f), glm::mat4(1.0f)};
    bool m_frameHasPose = false;
    bool m_frameHasVideo = false;
    struct PassthroughState;
    std::unique_ptr<PassthroughState> m_pt;

    // Статистика
    float m_deltaTime;
    float m_lastFrameTime;
    uint64_t m_renderFrames = 0;
    std::chrono::steady_clock::time_point m_statsStart;
    double m_poseAgeMsSum = 0;
    double m_videoAgeMsSum = 0;
    uint64_t m_videoAgeCount = 0;

    // Splash: 0-3 c надписи, 3-6 c появление видео/3D/UI, 6-9 c надписи гаснут
    bool m_splashActive = true;
    bool m_splashStarted = false;
    std::chrono::steady_clock::time_point m_splashStart;
    float m_videoOpacity = 0.0f;
    float m_3dObjectsOpacity = 0.0f;
    float m_uiOpacity = 0.0f;
    float m_titleOpacity = 0.0f;

    // LiDAR → LensEngine (DLIO, облако точек) в отдельном потоке, чтобы не задерживать IMU
    std::thread m_depthThread;
    std::mutex m_depthMutex;
    std::condition_variable m_depthCv;
    std::shared_ptr<sensorstream::DepthFrame> m_pendingDepth;
    std::shared_ptr<sensorstream::DepthFrame> m_overlayDepth;   // для наложения LiDAR в рендере (клавиша L)
    bool m_depthOverlay = false;
    // Реализм 3D-объектов (клавиши K, H, E; переменные ARL_OCCLUSION / ARL_SHADOWS / ARL_LIGHTING)
    bool m_occlusion = true;          // реальные предметы закрывают виртуальные (LiDAR)
    bool m_shadows = true;            // тени объектов на реальный пол
    bool m_lighting = true;           // свет и отражения по видео комнаты
    int m_mountSetting = -1;          // M: -1 авто, 0/90/180/270
    std::atomic<int> m_depthW{0};
    std::atomic<int> m_depthH{0};
    std::atomic<uint64_t> m_depthCount{0};   // кадров глубины всего (для частоты в записи)
    uint64_t m_depthCountLast = 0;
    double m_depthFps = 0.0;
    std::chrono::steady_clock::time_point m_statePoll{};

    // Панель статуса (живые данные потока и трекинга)
    std::shared_ptr<Text> m_cameraText;
    std::shared_ptr<Text> m_poseText;
    std::shared_ptr<Text> m_imuText;
    std::shared_ptr<Text> m_connectionText;
    std::chrono::steady_clock::time_point m_hudUpdate{};
    void updateHud();

    // Запись датчиков для проверки «по линейке»: управление из Python-панели через файл команд
    // (record=<путь> — начать/остановить, stage=<N> — метка этапа, text=…, expect=… — подсказка на экране)
    std::unique_ptr<SensorRecorder> m_recorder;
    std::string m_cmdPath;
    std::string m_recordPath;
    std::string m_stageText;
    std::string m_stageExpect;
    int m_recordStage = -1;
    std::chrono::steady_clock::time_point m_cmdPoll{};
    bool m_stageStartValid = false;
    glm::dvec3 m_stageStartPos{0.0};
    glm::dquat m_stageStartQuat{1, 0, 0, 0};
    std::shared_ptr<Text> m_recordText;
    void pollRecordCommands();
    void recordMarker(int stage);
    std::atomic<bool> m_depthRunning{false};
};

#endif // APPLICATION_H
