#!/usr/bin/env python3
"""Запись датчиков по этапам («по линейке») и разбор.

Лаунчер пишет файл GLSKREC1: IMU, карты глубины, позы трекера и метки этапов.
Здесь — список этапов, файл команд для лаунчера и отчёт по готовой записи.

    python3 tools/record_session.py <запись.bin>     # отчёт в консоль и в <запись>.txt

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
T_IMU, T_DEPTH, T_POSE, T_MARKER, T_META = 1, 2, 3, 4, 5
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


# ---------------------------------------------------------------------------------------------
# Сценарий и файл команд
# ---------------------------------------------------------------------------------------------
def stages_path():
    return Path.home() / ".config" / "glaski" / "record_stages.json"


def load_stages():
    """Сценарий по умолчанию или свой из ~/.config/glaski/record_stages.json."""
    try:
        custom = json.loads(stages_path().read_text(encoding="utf-8"))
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
def parse(path):
    rec = {"imu": [], "poses": [], "markers": [], "depth_frames": 0, "depth_size": None, "meta": []}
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
                t, w, h = struct.unpack("<qHH", data[:12])
                rec["depth_frames"] += 1
                if rec["depth_size"] is None:
                    rec["depth_size"] = (w, h)
            elif kind == T_META:
                rec["meta"].append(data.decode("utf-8", "replace"))
    rec["imu"].sort(key=lambda s: s[0])
    rec["poses"].sort(key=lambda s: s[0])
    rec["markers"].sort(key=lambda m: m[0] if m[0] > 0 else m[1])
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
    # v + 2w(q x v) + 2 q x (q x v)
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
    f0 = qrot(qmul(a[0], CAM_IN_DEVICE), (0.0, 0.0, 1.0))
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


def fmt_row(name, v):
    if v is None:
        return f"  {name:<8} нет данных"
    return f"  {name:<8} вправо {v[0] * 100:6.1f}  вперёд {v[1] * 100:6.1f}  вверх {v[2] * 100:6.1f} см   поворот {v[3]:+5.0f}°"


def report_lines(path):
    rec = parse(path)
    rec["pose_times"] = [p[0] for p in rec["poses"]]
    stages = load_stages()
    markers = rec["markers"]
    out = []
    out.append(f"Запись: {path}")
    out.append(f"IMU: {len(rec['imu'])} сэмплов, кадров глубины: {rec['depth_frames']}"
               + (f" ({rec['depth_size'][0]}x{rec['depth_size'][1]})" if rec["depth_size"] else "")
               + f", поз трекера: {len(rec['poses'])}, меток: {len(markers)}")
    if not markers:
        out.append("Меток этапов нет — запись слишком короткая или лаунчер не получал команды.")
        return out
    if rec["imu"]:
        span = (rec["imu"][-1][0] - rec["imu"][0][0]) * 1e-9
        out.append(f"Длительность: {span:.1f} с, IMU {len(rec['imu']) / max(span, 1e-3):.0f} Гц")
    if not any(p[1] for p in rec["poses"]):
        out.append("ВНИМАНИЕ: ни одной позы с позицией — трекинг остался 3DoF, камера в пространстве не двигалась.")

    snaps = imu_snapshots(rec)
    total = {"frames": 0, "ok": 0, "six": 0}
    exp_sum = {"right": 0.0, "forward": 0.0, "up": 0.0}
    lid_sum = {"right": 0.0, "forward": 0.0, "up": 0.0}
    imu_sum = {"right": 0.0, "forward": 0.0, "up": 0.0}
    origin = None
    returns = []

    for i, m in enumerate(markers):
        k = m[2]
        if i + 1 >= len(markers):
            out.append(f"Этап {k}: {stages[k]['text'] if k < len(stages) else ''} — последний, движение не измерено")
            break
        nxt = markers[i + 1]
        st = stages[k] if k < len(stages) else {"text": "", "right": 0, "forward": 0, "up": 0, "yaw": 0}
        t0 = m[0] if m[0] > 0 else m[1]
        t1 = nxt[0] if nxt[0] > 0 else nxt[1]
        lid, stats = lidar_stage(rec, k, t0, t1)
        imu = imu_stage(snaps, k) if snaps else None
        exp = (st["right"], st["forward"], st["up"], st["yaw"])
        out.append("")
        out.append(f"Этап {k}: {st['text']}  ({(t1 - t0) * 1e-9:.1f} с)")
        out.append(fmt_row("ожидалось", exp))
        out.append(fmt_row("LiDAR", lid))
        out.append(fmt_row("IMU", imu))
        if stats:
            out.append(f"  ICP: совпало {stats['ok'] * 100:.0f}% кадров, rmse {stats['rmse']:.1f} мм, "
                       f"inliers {stats['inl']:.2f}, точек {stats['pts']:.0f}, с позицией {stats['six'] * 100:.0f}%")
            total["frames"] += stats["frames"]
            total["ok"] += stats["ok"] * stats["frames"]
            total["six"] += stats["six"] * stats["frames"]
        for j, key in enumerate(("right", "forward", "up")):
            if exp[j] >= 0.05:
                exp_sum[key] += exp[j]
                if lid:
                    lid_sum[key] += lid[j]
                if imu:
                    imu_sum[key] += imu[j]
        # возврат в исходную точку: накопленное смещение от начала записи
        if lid and origin is None and k == 0:
            origin = pose_at(rec["poses"], rec["pose_times"], t0)
        if lid and origin is not None and exp[0] < -0.05 or (lid and origin is not None and exp[1] < -0.05):
            end = pose_at(rec["poses"], rec["pose_times"], t1)
            if end:
                drift = math.sqrt(sum((end[6][i] - origin[6][i]) ** 2 for i in range(3)))
                returns.append((k, drift))

    out.append("")
    out.append("Итог")
    if total["frames"]:
        out.append(f"  ICP: совпало {total['ok'] / total['frames'] * 100:.0f}% кадров, "
                   f"с позицией {total['six'] / total['frames'] * 100:.0f}%")
    names = {"right": "вправо", "forward": "вперёд", "up": "вверх"}
    verdict = []
    for key in ("right", "forward", "up"):
        if exp_sum[key] >= 0.05:
            lr = lid_sum[key] / exp_sum[key]
            ir = imu_sum[key] / exp_sum[key] if snaps else None
            out.append(f"  Масштаб «{names[key]}»: LiDAR {lr:.2f}"
                       + (f", IMU {ir:.2f}" if ir is not None else "") + "  (1.00 — точное совпадение с линейкой)")
            if lr < 0.6:
                verdict.append(f"LiDAR занижает смещение «{names[key]}» в {1 / max(lr, 0.01):.1f} раза")
            elif lr > 1.5:
                verdict.append(f"LiDAR завышает смещение «{names[key]}» в {lr:.1f} раза")
    for k, drift in returns:
        out.append(f"  После возврата на этапе {k} уход от исходной точки: {drift * 100:.1f} см")
        if drift > 0.05:
            verdict.append(f"после возврата на этапе {k} камера осталась в {drift * 100:.0f} см от исходной точки (дрейф)")
    if total["frames"] and total["ok"] / total["frames"] < 0.5:
        verdict.append(f"ICP совмещается только в {total['ok'] / total['frames'] * 100:.0f}% кадров — позиция по LiDAR ненадёжна")
    if verdict:
        out.append("  Вывод: " + "; ".join(verdict) + ".")
    else:
        out.append("  Вывод: смещение по LiDAR совпадает с линейкой в пределах погрешности.")
    return out


def report(path):
    return "\n".join(report_lines(path)) + "\n"


if __name__ == "__main__":
    if len(sys.argv) < 2:
        print(__doc__)
        sys.exit(1)
    text = report(sys.argv[1])
    print(text, end="")
    try:
        Path(sys.argv[1] + ".txt").write_text(text, encoding="utf-8")
        print(f"Отчёт сохранён: {sys.argv[1]}.txt")
    except OSError as e:
        print(f"Не удалось сохранить отчёт: {e}")
