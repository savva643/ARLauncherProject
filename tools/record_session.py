#!/usr/bin/env python3
"""Запись датчиков по этапам («по линейке»), разбор и выгрузка JSON.

Лаунчер пишет файл GLSKREC1: IMU, карты глубины, позы трекера и метки этапов.
Здесь — список этапов, файл команд для лаунчера, отчёт по записи и JSON для разбора на другой машине.

    python3 tools/record_session.py <запись.bin>                    # отчёт в консоль и в <запись>.txt
    python3 tools/record_session.py <запись.bin> --json <куда.json>  # ещё и JSON с данными

Свой сценарий (расстояния в метрах, поворот в градусах) — ~/.config/glaski/record_stages.json:
    [{"text": "...", "right": 0.1, "forward": 0, "up": 0, "yaw": 0}, ...]
"""

import bisect
import json
import math
import os
import struct
import sys
from pathlib import Path

MAGIC = b"GLSKREC1"
T_IMU, T_DEPTH, T_POSE, T_MARKER, T_META, T_STATE = 1, 2, 3, 4, 5, 6
G = 9.80665

# Оси камеры iPhone (OpenCV: x вправо, y вниз, z вперёд) в осях устройства CoreMotion
DEVICE_FROM_CAMERA_CV = ((0.0, -1.0, 0.0), (-1.0, 0.0, 0.0), (0.0, 0.0, -1.0))

# Этап k — это движение между меткой k и меткой k+1. Ожидаемый сдвиг задаётся в осях камеры
# в начале этапа: вправо, вперёд, вверх (метры) и поворот вокруг вертикали (градусы, + вправо).
DEFAULT_STAGES = [
    {"text": "Положите телефон на стол камерой на комнату и не трогайте 5 секунд",
     "right": 0.0, "forward": 0.0, "up": 0.0, "yaw": 0.0},
    {"text": "Сдвиньте телефон на 10 см ВПРАВО по линейке и остановитесь",
     "right": 0.10, "forward": 0.0, "up": 0.0, "yaw": 0.0},
    {"text": "Ещё на 10 см ВПРАВО (всего 20 см) и остановитесь",
     "right": 0.10, "forward": 0.0, "up": 0.0, "yaw": 0.0},
    {"text": "Верните телефон на 20 см ВЛЕВО — в исходную точку",
     "right": -0.20, "forward": 0.0, "up": 0.0, "yaw": 0.0},
    {"text": "Сдвиньте на 10 см ВПЕРЁД (от себя) и остановитесь",
     "right": 0.0, "forward": 0.10, "up": 0.0, "yaw": 0.0},
    {"text": "Верните на 10 см НАЗАД — в исходную точку",
     "right": 0.0, "forward": -0.10, "up": 0.0, "yaw": 0.0},
    {"text": "Поднимите телефон на 10 см ВВЕРХ и остановитесь",
     "right": 0.0, "forward": 0.0, "up": 0.10, "yaw": 0.0},
    {"text": "Опустите на 10 см ВНИЗ — обратно на стол",
     "right": 0.0, "forward": 0.0, "up": -0.10, "yaw": 0.0},
    {"text": "Поверните телефон на 90° ВПРАВО на месте, не сдвигая",
     "right": 0.0, "forward": 0.0, "up": 0.0, "yaw": 90.0},
    {"text": "Поверните обратно на 90° ВЛЕВО",
     "right": 0.0, "forward": 0.0, "up": 0.0, "yaw": -90.0},
    {"text": "Положите телефон и не трогайте 3 секунды",
     "right": 0.0, "forward": 0.0, "up": 0.0, "yaw": 0.0},
]

# «Телепорт»: скачок позы между соседними кадрами глубины, быстрее чем можно двигать рукой
JUMP_POS_M = 0.08       # больше 8 см за один кадр
JUMP_ANGLE_DEG = 15.0   # больше 15° за один кадр


# ---------------------------------------------------------------------------------------------
# Сценарий и файл команд
# ---------------------------------------------------------------------------------------------
def stages_path():
    return Path.home() / ".config" / "glaski" / "record_stages.json"


def session_path():
    return Path.home() / ".config" / "glaski" / "record_session.json"


def load_session():
    """Общие настройки записи. user_side: с какой стороны человек — со стороны экрана или со стороны камеры."""
    try:
        s = json.loads(session_path().read_text(encoding="utf-8"))
        if isinstance(s, dict):
            return {"user_side": "camera" if s.get("user_side") == "camera" else "screen"}
    except (OSError, ValueError):
        pass
    return {"user_side": "screen"}


def save_session(user_side):
    p = session_path()
    p.parent.mkdir(parents=True, exist_ok=True)
    p.write_text(json.dumps({"user_side": user_side}, ensure_ascii=False), encoding="utf-8")


def load_stages():
    """Сценарий по умолчанию или свой из ~/.config/glaski/record_stages.json (список или {"stages": [...]})."""
    try:
        custom = json.loads(stages_path().read_text(encoding="utf-8"))
        if isinstance(custom, dict):
            custom = custom.get("stages")
        if isinstance(custom, list) and custom:
            out = []
            for s in custom:
                out.append({"text": str(s.get("text", "")),
                            "right": float(s.get("right", 0.0)), "forward": float(s.get("forward", 0.0)),
                            "up": float(s.get("up", 0.0)), "yaw": float(s.get("yaw", 0.0))})
            return out
    except (OSError, ValueError, TypeError):
        pass
    return [dict(s) for s in DEFAULT_STAGES]


def expect_text(stage):
    parts = []
    for key, name in (("right", "вправо"), ("forward", "вперёд"), ("up", "вверх")):
        v = float(stage.get(key, 0.0))
        if abs(v) >= 0.005:
            parts.append(f"{name} {abs(v) * 100:.0f} см" + ("" if v > 0 else " (обратно)"))
    yaw = float(stage.get("yaw", 0.0))
    if abs(yaw) >= 1.0:
        parts.append(f"поворот {abs(yaw):.0f}° " + ("вправо" if yaw > 0 else "влево"))
    return ", ".join(parts) if parts else "покой"


def cmd_path():
    return Path(os.environ.get("ARL_CMD_FILE") or (Path.home() / ".local" / "share" / "glaski" / "cmd"))


def write_cmd(record_path, stage, text, expect):
    """Полное желаемое состояние: путь записи (пусто — стоп), номер этапа и подсказка на экран."""
    p = cmd_path()
    p.parent.mkdir(parents=True, exist_ok=True)
    tmp = p.with_suffix(".tmp")
    tmp.write_text(f"record={record_path}\nstage={stage}\ntext={text}\nexpect={expect}\n", encoding="utf-8")
    os.replace(tmp, p)


def clear_cmd():
    try:
        cmd_path().unlink()
    except OSError:
        pass


# ---------------------------------------------------------------------------------------------
# Разбор файла
# ---------------------------------------------------------------------------------------------
def depth_stats(data, w, h):
    """По карте глубины: сколько ненулевых точек, сколько дальше 5 и 15 см, min/median/max по ненулевым (метры)."""
    n = w * h
    try:
        import numpy as np
        d = np.frombuffer(data, dtype="<f2", count=n, offset=28).astype(np.float32)
        nz = d[np.isfinite(d) & (d > 0.0)]
        if nz.size == 0:
            return (0, 0, 0, 0.0, 0.0, 0.0)
        return (int(nz.size), int(np.count_nonzero(nz > 0.05)), int(np.count_nonzero(nz > 0.15)),
                float(nz.min()), float(np.median(nz)), float(nz.max()))
    except Exception:  # noqa: BLE001 — без numpy считаем по выборке
        vals = struct.unpack_from(f"<{n}e", data, 28)
        step = max(1, n // 4096)
        sample = sorted(v for v in vals[::step] if v == v and v != float("inf") and v > 0.0)
        if not sample:
            return (0, 0, 0, 0.0, 0.0, 0.0)
        return (len(sample) * step, sum(1 for v in sample if v > 0.05) * step,
                sum(1 for v in sample if v > 0.15) * step, sample[0], sample[len(sample) // 2], sample[-1])


def parse(path):
    rec = {"imu": [], "poses": [], "markers": [], "depth": [], "state": [], "meta": []}
    with open(path, "rb") as f:
        if f.read(8) != MAGIC:
            raise ValueError("это не файл записи GlaskiOS")
        while True:
            head = f.read(5)
            if len(head) < 5:
                break
            kind, size = head[0], struct.unpack("<I", head[1:])[0]
            data = f.read(size)
            if len(data) < size:
                break
            if kind == T_IMU and size >= 36:
                t, gx, gy, gz, ax, ay, az, has = struct.unpack("<q6fB3x", data[:36])
                rec["imu"].append((t, gx, gy, gz, ax, ay, az, bool(has)))
            elif kind == T_POSE and size >= 80:
                v = struct.unpack("<q4B2fI3d4d", data[:80])
                rec["poses"].append((v[0], bool(v[1]), bool(v[2]), v[5], v[6], v[7], v[8:11], v[11:15]))
            elif kind == T_MARKER and size >= 20:
                phone_ns, pc_ns, stage = struct.unpack("<qqi", data[:20])
                rec["markers"].append((phone_ns, pc_ns, stage))
            elif kind == T_DEPTH and size >= 28:
                t, w, h, fx, fy, cx, cy = struct.unpack("<qHH4f", data[:28])
                nz, v5, v15, mn, md, mx = depth_stats(data, w, h) if size >= 28 + w * h * 2 else (0, 0, 0, 0.0, 0.0, 0.0)
                rec["depth"].append((t, w, h, fx, fy, cx, cy, nz, v5, v15, mn, md, mx))
            elif kind == T_STATE and size >= 106:
                v = struct.unpack("<qq8B6d2I2HfiffiH", data[:106])
                rec["state"].append(v + (data[106:106 + v[25]].decode("utf-8", "replace"),))   # 25 — длина строки режима
            elif kind == T_META:
                rec["meta"].append(data.decode("utf-8", "replace"))
    rec["imu"].sort(key=lambda s: s[0])
    rec["poses"].sort(key=lambda s: s[0])
    rec["depth"].sort(key=lambda s: s[0])
    rec["markers"].sort(key=lambda m: m[0] if m[0] > 0 else m[1])
    rec["pose_times"] = [p[0] for p in rec["poses"]]
    return rec


# ---------------------------------------------------------------------------------------------
# Кватернионы (w, x, y, z)
# ---------------------------------------------------------------------------------------------
def qmul(a, b):
    aw, ax, ay, az = a
    bw, bx, by, bz = b
    return (aw * bw - ax * bx - ay * by - az * bz,
            aw * bx + ax * bw + ay * bz - az * by,
            aw * by - ax * bz + ay * bw + az * bx,
            aw * bz + ax * by - ay * bx + az * bw)


def qconj(q):
    return (q[0], -q[1], -q[2], -q[3])


def qnorm(q):
    n = math.sqrt(sum(c * c for c in q)) or 1.0
    return tuple(c / n for c in q)


def qrot(q, v):
    w, x, y, z = q
    vx, vy, vz = v
    tx, ty, tz = 2.0 * (y * vz - z * vy), 2.0 * (z * vx - x * vz), 2.0 * (x * vy - y * vx)
    return (vx + w * tx + (y * tz - z * ty),
            vy + w * ty + (z * tx - x * tz),
            vz + w * tz + (x * ty - y * tx))


def qexp(w):
    a = math.sqrt(w[0] * w[0] + w[1] * w[1] + w[2] * w[2])
    if a < 1e-12:
        return qnorm((1.0, 0.5 * w[0], 0.5 * w[1], 0.5 * w[2]))
    s = math.sin(0.5 * a) / a
    return (math.cos(0.5 * a), w[0] * s, w[1] * s, w[2] * s)


def qangle_deg(a, b):
    """Угол между двумя ориентациями, градусы."""
    d = abs(a[0] * b[0] + a[1] * b[1] + a[2] * b[2] + a[3] * b[3])
    return math.degrees(2.0 * math.acos(max(-1.0, min(1.0, d))))


def quat_from_matrix(m):
    m00, m01, m02 = m[0]
    m10, m11, m12 = m[1]
    m20, m21, m22 = m[2]
    tr = m00 + m11 + m22
    if tr > 0:
        s = math.sqrt(tr + 1.0) * 2
        q = (0.25 * s, (m21 - m12) / s, (m02 - m20) / s, (m10 - m01) / s)
    elif m00 > m11 and m00 > m22:
        s = math.sqrt(1.0 + m00 - m11 - m22) * 2
        q = ((m21 - m12) / s, 0.25 * s, (m01 + m10) / s, (m02 + m20) / s)
    elif m11 > m22:
        s = math.sqrt(1.0 + m11 - m00 - m22) * 2
        q = ((m02 - m20) / s, (m01 + m10) / s, 0.25 * s, (m12 + m21) / s)
    else:
        s = math.sqrt(1.0 + m22 - m00 - m11) * 2
        q = ((m10 - m01) / s, (m02 + m20) / s, (m12 + m21) / s, 0.25 * s)
    return qnorm(q)


def quat_from_to(u, z):
    """Поворот, переводящий единичный вектор u в z."""
    d = max(-1.0, min(1.0, u[0] * z[0] + u[1] * z[1] + u[2] * z[2]))
    if d > 1 - 1e-9:
        return (1.0, 0.0, 0.0, 0.0)
    if d < -1 + 1e-9:
        return (0.0, 1.0, 0.0, 0.0)
    axis = (u[1] * z[2] - u[2] * z[1], u[2] * z[0] - u[0] * z[2], u[0] * z[1] - u[1] * z[0])
    n = math.sqrt(sum(c * c for c in axis))
    a = math.acos(d)
    s = math.sin(0.5 * a) / n
    return (math.cos(0.5 * a), axis[0] * s, axis[1] * s, axis[2] * s)


CAM_IN_DEVICE = quat_from_matrix(DEVICE_FROM_CAMERA_CV)


def wrap_deg(a):
    while a > 180.0:
        a -= 360.0
    while a < -180.0:
        a += 360.0
    return a


# ---------------------------------------------------------------------------------------------
# Оценки по этапам
# ---------------------------------------------------------------------------------------------
def imu_snapshots(rec):
    """Интегрируем IMU (гироскоп + акселерометр) и снимаем состояние на каждой метке.
    Скорость на метках обнуляем: телефон в этот момент стоит."""
    imu, markers = rec["imu"], rec["markers"]
    timed = [(m[0], m[2]) for m in markers if m[0] > 0]
    if len(imu) < 50 or len(timed) < 2:
        return None
    acc = [s for s in imu if s[7]][:100]
    if len(acc) < 10:
        return None
    avg = [sum(s[4 + i] for s in acc) / len(acc) for i in range(3)]
    n = math.sqrt(sum(c * c for c in avg)) or 1.0
    q = quat_from_to(tuple(c / n for c in avg), (0.0, 0.0, 1.0))   # мир: Z вверх
    # bias гироскопа — по первому этапу (покой)
    rest = [s for s in imu if s[0] <= timed[1][0]] or imu[:100]
    bias = [sum(s[1 + i] for s in rest) / len(rest) for i in range(3)]

    snaps, v, p, mi, t_prev = {}, [0.0, 0.0, 0.0], [0.0, 0.0, 0.0], 0, imu[0][0]
    for s in imu:
        while mi < len(timed) and s[0] > timed[mi][0]:
            snaps[timed[mi][1]] = (q, tuple(p))
            v = [0.0, 0.0, 0.0]
            mi += 1
        dt = (s[0] - t_prev) * 1e-9
        t_prev = s[0]
        if dt <= 0 or dt > 0.1:
            continue
        q = qnorm(qmul(q, qexp(((s[1] - bias[0]) * dt, (s[2] - bias[1]) * dt, (s[3] - bias[2]) * dt))))
        if s[7]:
            a = qrot(q, (s[4], s[5], s[6]))
            v = [v[0] + a[0] * dt, v[1] + a[1] * dt, v[2] + (a[2] - G) * dt]
            p = [p[i] + v[i] * dt for i in range(3)]
    while mi < len(timed):
        snaps[timed[mi][1]] = (q, tuple(p))
        mi += 1
    return snaps


def imu_stage(snaps, k):
    """Сдвиг между метками k и k+1 в осях камеры: (вправо, вперёд, вверх, поворот °)."""
    a, b = snaps.get(k), snaps.get(k + 1)
    if not a or not b:
        return None
    d = tuple(b[1][i] - a[1][i] for i in range(3))
    q_cam = qmul(a[0], CAM_IN_DEVICE)                 # мир -> камера (OpenCV)
    local = qrot(qconj(q_cam), d)
    f0 = qrot(q_cam, (0.0, 0.0, 1.0))
    f1 = qrot(qmul(b[0], CAM_IN_DEVICE), (0.0, 0.0, 1.0))
    yaw = wrap_deg(math.degrees(math.atan2(f1[0], f1[1]) - math.atan2(f0[0], f0[1])))
    return (local[0], local[2], -local[1], yaw)


def pose_at(poses, times, t):
    i = bisect.bisect_right(times, t) - 1
    return poses[i] if i >= 0 else None


def lidar_stage(rec, k, t0, t1):
    """Сдвиг по позе трекера между метками k и k+1: (вправо, вперёд, вверх, поворот °) и статистика ICP."""
    poses, times = rec["poses"], rec["pose_times"]
    a, b = pose_at(poses, times, t0), pose_at(poses, times, t1)
    if not a or not b:
        return None, None
    d = tuple(b[6][i] - a[6][i] for i in range(3))
    local = qrot(qconj(a[7]), d)                      # оси глаза: x вправо, y вверх, z назад
    f0, f1 = qrot(a[7], (0.0, 0.0, -1.0)), qrot(b[7], (0.0, 0.0, -1.0))
    yaw = wrap_deg(math.degrees(math.atan2(f1[0], -f1[2]) - math.atan2(f0[0], -f0[2])))
    lo, hi = bisect.bisect_left(times, t0), bisect.bisect_right(times, t1)
    seg = poses[lo:hi]
    stats = None
    if seg:
        ok = sum(1 for s in seg if s[2])
        six = sum(1 for s in seg if s[1])
        good = [s for s in seg if s[2]]
        stats = {"frames": len(seg), "ok": ok / len(seg), "six": six / len(seg),
                 "rmse": (sum(s[3] for s in good) / len(good)) if good else 0.0,
                 "inl": (sum(s[4] for s in good) / len(good)) if good else 0.0,
                 "pts": sum(s[5] for s in seg) / len(seg)}
    return (local[0], -local[2], local[1], yaw), stats


def find_jumps(rec):
    """«Телепорты»: скачки позиции или ориентации между соседними кадрами глубины."""
    poses = rec["poses"]
    out = []
    for a, b in zip(poses, poses[1:]):
        dt = (b[0] - a[0]) * 1e-9
        if dt <= 0 or dt > 0.5:
            continue
        d = math.sqrt(sum((b[6][i] - a[6][i]) ** 2 for i in range(3)))
        ang = qangle_deg(a[7], b[7])
        if d > JUMP_POS_M or ang > JUMP_ANGLE_DEG:
            out.append({"t_ns": b[0], "dt_s": dt, "step_m": d, "angle_deg": ang, "speed_mps": d / dt})
    return out


def stage_of_time(markers, t):
    cur = None
    for m in markers:
        if (m[0] if m[0] > 0 else m[1]) <= t:
            cur = m[2]
    return cur


def fmt_row(name, v):
    if v is None:
        return f"  {name:<8} нет данных"
    return (f"  {name:<8} вправо {v[0] * 100:6.1f}  вперёд {v[1] * 100:6.1f}  вверх {v[2] * 100:6.1f} см"
            f"   поворот {v[3]:+5.0f}°")


def vec_dict(v):
    if v is None:
        return None
    return {"right_m": v[0], "forward_m": v[1], "up_m": v[2], "yaw_deg": v[3]}


def analyze(rec, stages, name="", session=None):
    """Возвращает (строки отчёта, данные для JSON)."""
    markers = rec["markers"]
    out = []
    if name:
        out.append(f"Запись: {name}")
    # Поза трекера считается в осях глаза — от того, кто смотрит в экран телефона. Если человек стоит со стороны
    # камеры (телефон смотрит на него), его «вправо» и «вперёд» — это «влево» и «назад» в осях глаза.
    session = session or load_session()
    mirror = session.get("user_side") == "camera"
    result = {"stages": [], "summary": {}, "verdict": [], "session": dict(session)}
    size = f" ({rec['depth'][0][1]}x{rec['depth'][0][2]})" if rec["depth"] else ""
    out.append(f"IMU: {len(rec['imu'])} сэмплов, кадров глубины: {len(rec['depth'])}{size}, "
               f"поз трекера: {len(rec['poses'])}, меток: {len(markers)}")
    if not markers:
        out.append("Меток этапов нет — запись слишком короткая или лаунчер не получал команды.")
        return out, result
    if rec["imu"]:
        span = (rec["imu"][-1][0] - rec["imu"][0][0]) * 1e-9
        out.append(f"Длительность: {span:.1f} с, IMU {len(rec['imu']) / max(span, 1e-3):.0f} Гц")
        result["summary"]["duration_s"] = span
    if not any(p[1] for p in rec["poses"]):
        out.append("ВНИМАНИЕ: ни одной позы с позицией — трекинг остался 3DoF, камера в пространстве не двигалась.")

    out.append("Направления «вправо / вперёд / поворот» — "
               + ("от вас: телефон смотрит камерой на вас" if mirror
                  else "с точки зрения того, кто смотрит в экран телефона")
               + "; «вверх» — от пола")

    # Карты глубины: есть ли в них вообще точки
    dp = rec["depth"]
    depth_empty = False
    if dp:
        with_nz = sum(1 for x in dp if x[7] > 0)
        with_far = sum(1 for x in dp if x[9] > 0)
        out.append(f"Глубина: кадров с ненулевыми точками {with_nz} из {len(dp)}, с точками дальше 15 см {with_far} из {len(dp)}")
        depth_empty = with_far == 0
        if depth_empty:
            out.append("  Карты глубины пустые: ICP не может запуститься, позиция по LiDAR не считается вовсе.")
        result["summary"]["depth"] = {"frames": len(dp), "with_nonzero": with_nz, "with_points_gt_15cm": with_far}

    # Состояние потока: подключение телефона, видео, IMU, глубина, режим трекинга
    st = rec["state"]
    if st:
        span = (st[-1][0] - st[0][0]) * 1e-9
        conn = [s for s in st if s[2]]
        if not conn:
            out.append("Телефон: во время записи не был подключён — датчиков в записи нет, такой записи не хватает.")
            result["summary"]["stream"] = {"connected_s": 0.0, "problems": ["телефон не подключён"]}
        else:
            # время подключения — по интервалам между снимками, а не по их числу
            connected_s = sum((st[i + 1][0] - st[i][0]) * 1e-9 for i in range(len(st) - 1) if st[i][2])
            lost = max(0.0, span - connected_s)
            out.append(f"Телефон: подключён {connected_s:.0f} с из {span:.0f} с"
                       + (f", обрывы связи {lost:.0f} с" if lost >= 1 else ""))
            n = len(conn)
            avg = lambda i: sum(s[i] for s in conn) / n
            # поля снимка: 0 pc, 1 phone, 2..8 флаги (9 — резерв), 10 часы, 11 IMU, 12/13 видео, 14 Мбит, 15 задержка,
            # 16/17 размер видео, 18/19 размер глубины, 20 частота глубины, 21 крепление, 22 rmse, 23 inliers, 24 ключевые кадры, 26 режим
            out.append(f"Видео {conn[-1][16]}x{conn[-1][17]} {avg(13):.0f} к/с, IMU {avg(11):.0f} Гц, "
                       f"глубина {conn[-1][18]}x{conn[-1][19]} {avg(20):.0f} к/с, смещение часов {avg(10):.1f} мс, "
                       f"крепление {conn[-1][21]}°, режим «{conn[-1][26]}»")
            problems = []
            if avg(20) < 1.0:
                problems.append("глубина от телефона не приходила")
            if avg(11) < 50:
                problems.append(f"IMU всего {avg(11):.0f} Гц")
            if not all(s[4] for s in conn):
                problems.append("часы телефона не синхронизированы")
            if problems:
                out.append("  Проблемы потока: " + "; ".join(problems))
            result["summary"]["stream"] = {
                "connected_s": len(conn) * 0.5, "span_s": span, "video": [conn[-1][16], conn[-1][17]],
                "video_fps": avg(13), "imu_hz": avg(11), "depth": [conn[-1][18], conn[-1][19]],
                "depth_fps": avg(20), "clock_offset_ms": avg(10), "mount_roll_deg": conn[-1][21],
                "mode": conn[-1][26], "problems": problems}

    snaps = imu_snapshots(rec)
    total = {"frames": 0, "ok": 0.0, "six": 0.0}
    exp_sum = {"right": 0.0, "forward": 0.0, "up": 0.0}
    lid_sum = {"right": 0.0, "forward": 0.0, "up": 0.0}
    imu_sum = {"right": 0.0, "forward": 0.0, "up": 0.0}
    origin, returns, verdict = None, [], []

    for i, m in enumerate(markers):
        k = m[2]
        st = stages[k] if k < len(stages) else {"text": "", "right": 0, "forward": 0, "up": 0, "yaw": 0}
        if i + 1 >= len(markers):
            out.append("")
            out.append(f"Этап {k}: {st['text']} — последний, движение не измерено")
            break
        nxt = markers[i + 1]
        t0 = m[0] if m[0] > 0 else m[1]
        t1 = nxt[0] if nxt[0] > 0 else nxt[1]
        lid, stats = lidar_stage(rec, k, t0, t1)
        imu = imu_stage(snaps, k) if snaps else None
        exp = (st["right"], st["forward"], st["up"], st["yaw"])
        if mirror:
            # «вправо» и «вперёд» у человека со стороны камеры — обратные осям глаза; поворот по часовой стрелке
            # (его «вправо») в осях глаза положителен, поэтому знак поворота не меняем
            exp = (-exp[0], -exp[1], exp[2], exp[3])
        out.append("")
        out.append(f"Этап {k}: {st['text']}  ({(t1 - t0) * 1e-9:.1f} с)")
        out.append(fmt_row("ожидалось", exp))
        out.append(fmt_row("LiDAR", lid))
        # Смещение по одному IMU за этап не считаем: двойное интегрирование акселерометра за 10–20 с даёт метры дрейфа
        if imu:
            out.append(f"  IMU      поворот {imu[3]:+5.0f}° (смещение по IMU не показатель — дрейф акселерометра)")
        entry = {"stage": k, "text": st["text"], "duration_s": (t1 - t0) * 1e-9,
                 "expected": vec_dict(exp), "lidar": vec_dict(lid),
                 "imu": {"yaw_deg": imu[3]} if imu else None, "icp": stats}
        if stats:
            if stats["pts"] < 1:
                out.append("  ICP: не запускался — в кадрах нет точек с глубиной")
            else:
                out.append(f"  ICP: совпало {stats['ok'] * 100:.0f}% кадров, rmse {stats['rmse']:.1f} мм, "
                           f"inliers {stats['inl']:.2f}, точек {stats['pts']:.0f}")
            total["frames"] += stats["frames"]
            total["ok"] += stats["ok"] * stats["frames"]
            total["six"] += stats["six"] * stats["frames"]
        result["stages"].append(entry)
        for j, key in enumerate(("right", "forward", "up")):
            if exp[j] >= 0.05:
                exp_sum[key] += exp[j]
                if lid:
                    lid_sum[key] += lid[j]
                if imu:
                    imu_sum[key] += imu[j]
        # возврат в исходную точку: накопленное смещение от начала записи
        if origin is None and k == 0:
            origin = pose_at(rec["poses"], rec["pose_times"], t0)
        if lid and origin is not None and (exp[0] < -0.05 or exp[1] < -0.05 or exp[2] < -0.05):
            end = pose_at(rec["poses"], rec["pose_times"], t1)
            if end:
                drift = math.sqrt(sum((end[6][j] - origin[6][j]) ** 2 for j in range(3)))
                returns.append({"stage": k, "drift_m": drift})

    out.append("")
    out.append("Итог")
    summary = result["summary"]
    if total["frames"]:
        summary["icp_ok_ratio"] = total["ok"] / total["frames"]
        summary["sixdof_ratio"] = total["six"] / total["frames"]
        out.append(f"  ICP: совпало {summary['icp_ok_ratio'] * 100:.0f}% кадров, "
                   f"с позицией {summary['sixdof_ratio'] * 100:.0f}%")
    names = {"right": "вправо", "forward": "вперёд", "up": "вверх"}
    summary["scale"] = {}
    summary["drift_after_return"] = returns
    if depth_empty or total["ok"] == 0:
        out.append("  Масштаб и дрейф: не оценены — совмещение по LiDAR не работало, сравнивать не с чем")
    else:
        for key in ("right", "forward", "up"):
            if exp_sum[key] >= 0.05:
                lr = lid_sum[key] / exp_sum[key]
                summary["scale"][key] = {"lidar": lr}
                out.append(f"  Масштаб «{names[key]}»: LiDAR {lr:.2f}  (1.00 — точное совпадение с линейкой)")
                if lr < 0.6:
                    verdict.append(f"LiDAR занижает смещение «{names[key]}» в {1 / max(lr, 0.01):.1f} раза")
                elif lr > 1.5:
                    verdict.append(f"LiDAR завышает смещение «{names[key]}» в {lr:.1f} раза")
        for r in returns:
            out.append(f"  После возврата на этапе {r['stage']} уход от исходной точки: {r['drift_m'] * 100:.1f} см")
            if r["drift_m"] > 0.05:
                verdict.append(f"после возврата на этапе {r['stage']} камера осталась в {r['drift_m'] * 100:.0f} см "
                               "от исходной точки (дрейф)")

    # «Телепорты» во время движения
    jumps = find_jumps(rec)
    for j in jumps:
        j["stage"] = stage_of_time(markers, j["t_ns"])
    summary["jumps"] = jumps
    if jumps:
        worst = max(jumps, key=lambda j: j["step_m"])
        out.append(f"  Скачки позы («телепорты»): {len(jumps)} шт., самый большой {worst['step_m'] * 100:.0f} см "
                   f"за {worst['dt_s'] * 1000:.0f} мс (этап {worst['stage']})")
        for j in jumps[:8]:
            out.append(f"    этап {j['stage']}, t={j['t_ns'] * 1e-9:.2f} с: сдвиг {j['step_m'] * 100:.1f} см, "
                       f"поворот {j['angle_deg']:.1f}° за {j['dt_s'] * 1000:.0f} мс")
        if len(jumps) > 8:
            out.append(f"    … и ещё {len(jumps) - 8}")
        verdict.append(f"обнаружено скачков позы во время движения: {len(jumps)} — камера «телепортируется»")
    else:
        out.append("  Скачков позы во время движения нет.")

    if depth_empty:
        verdict.append("во всех кадрах глубины нет точек дальше 15 см — ICP не запускался, камера в пространстве не двигалась")
    elif total["frames"] and summary["icp_ok_ratio"] < 0.5:
        verdict.append(f"ICP совмещается только в {summary['icp_ok_ratio'] * 100:.0f}% кадров — позиция по LiDAR ненадёжна")
    result["verdict"] = verdict
    if verdict:
        out.append("  Вывод: " + "; ".join(verdict) + ".")
    else:
        out.append("  Вывод: смещение по LiDAR совпадает с линейкой в пределах погрешности.")
    return out, result


def report_lines(path):
    rec = parse(path)
    lines, _ = analyze(rec, load_stages(), path, load_session())
    return lines


def report(path):
    return "\n".join(report_lines(path)) + "\n"


def _r(x, nd=6):
    return round(float(x), nd)


def export_json(path, out_path):
    """Данные для разбора на другой машине: сводка, этапы, ряды поз, IMU и статистика глубины."""
    rec = parse(path)
    lines, result = analyze(rec, load_stages(), path, load_session())
    data = {
        "format": "glaski-record-1",
        "source": Path(path).name,
        "report": lines,
        "stages_script": load_stages(),
        "result": result,
        "markers": [[m[0], m[1], m[2]] for m in rec["markers"]],
        "poses": [[p[0], int(p[1]), int(p[2]), _r(p[3], 3), _r(p[4], 4), p[5],
                   _r(p[6][0]), _r(p[6][1]), _r(p[6][2]), _r(p[7][0]), _r(p[7][1]), _r(p[7][2]), _r(p[7][3])]
                  for p in rec["poses"]],
        "imu": [[s[0], _r(s[1]), _r(s[2]), _r(s[3]), _r(s[4]), _r(s[5]), _r(s[6])] for s in rec["imu"]],
        "depth": [[d[0], d[1], d[2], _r(d[3], 2), _r(d[4], 2), _r(d[5], 2), _r(d[6], 2), d[7], d[8], d[9],
                   _r(d[10], 3), _r(d[11], 3), _r(d[12], 3)] for d in rec["depth"]],
        "state": [[s[0], s[1], s[2], s[3], s[4], s[5], s[6], s[7], s[8], _r(s[10], 2), _r(s[11], 1), _r(s[12], 1),
                   _r(s[13], 1), _r(s[14], 2), _r(s[15], 1), s[16], s[17], s[18], s[19], _r(s[20], 1), s[21],
                   _r(s[22], 2), _r(s[23], 4), s[24], s[26]] for s in rec["state"]],
        "columns": {
            "state": ["pc_ns", "phone_ns", "connected", "protocol_v2", "clock_ok", "lidar_tracking", "occlusion",
                      "reprojection", "prediction", "clock_offset_ms", "imu_hz", "video_fps_rx", "video_fps_dec",
                      "megabits", "capture_to_decoded_ms", "video_w", "video_h", "depth_w", "depth_h", "depth_fps",
                      "mount_roll_deg", "lidar_rmse_mm", "lidar_inlier_ratio", "keyframes", "mode"],
            "poses": ["t_ns", "six_dof", "lidar_ok", "rmse_mm", "inlier_ratio", "valid_points", "x", "y", "z", "qw", "qx", "qy", "qz"],
            "imu": ["t_ns", "gx", "gy", "gz", "ax", "ay", "az"],
            "depth": ["t_ns", "w", "h", "fx", "fy", "cx", "cy", "nonzero_points", "points_gt_5cm",
                      "points_gt_15cm", "min_m", "median_m", "max_m"],
        },
    }
    Path(out_path).write_text(json.dumps(data, ensure_ascii=False, separators=(",", ":")), encoding="utf-8")
    return out_path


if __name__ == "__main__":
    args = [a for a in sys.argv[1:] if not a.startswith("--")]
    if not args:
        print(__doc__)
        sys.exit(1)
    text = report(args[0])
    print(text, end="")
    try:
        Path(args[0] + ".txt").write_text(text, encoding="utf-8")
        print(f"Отчёт сохранён: {args[0]}.txt")
    except OSError as e:
        print(f"Не удалось сохранить отчёт: {e}")
    if "--json" in sys.argv:
        out = sys.argv[sys.argv.index("--json") + 1]
        try:
            export_json(args[0], out)
            print(f"JSON выгружен: {out}")
        except (OSError, ValueError, IndexError) as e:
            print(f"Не удалось выгрузить JSON: {e}")
