#ifndef THREADSAFEMULTIVECTOR_H
#define THREADSAFEMULTIVECTOR_H


#include <QVector>
#include <QReadWriteLock>
#include <QReadLocker>
#include <QWriteLocker>
#include <QMap>
#include <QString>
#include <QDebug>
#include <chrono>
#include <utility>

class ThreadSafeMultiVector {
public:
    ~ThreadSafeMultiVector() {
        QWriteLocker locker(&rwLock);
        for (auto it = vectors.begin(); it != vectors.end(); ++it) {
            delete it.value().second;
        }
        vectors.clear();
        channelStates.clear();
    }

    // 添加一个新的 QVector 到容器中
    void addVectorfull(const QString& name, const QVector<float>& initialData = {}) {
        QWriteLocker locker(&rwLock);
        if (vectors.contains(name)) {
            qWarning() << "Vector with name" << name << "already exists.";
            return;
        }
        vectors[name] = {initialData, new QReadWriteLock};
    }

    void addVector(const QString& name) {
        QWriteLocker locker(&rwLock);
        if (vectors.contains(name)) {
            qWarning() << "Vector with name" << name << "already exists.";
            return;
        }
        vectors[name] = {QVector<float>(), new QReadWriteLock};
    }

    // 写入元素到指定的 QVector
    bool writeElement(const QString& name, int index, float value) {
        QReadLocker locker(&rwLock); // 读取 vectors 容器时需要锁
        auto it = vectors.find(name);
        if (it == vectors.end()) {
            qWarning() << "Vector with name" << name << "does not exist.";
            return false;
        }

        QWriteLocker vectorLocker(it.value().second); // 写入特定 QVector 时需要写锁
        if (index >= 0 && index < it.value().first.size()) {
            it.value().first[index] = value;
            return true;
        } else {
            qWarning() << "Index out of bounds in writeElement for vector" << name;
            return false;
        }
    }

    // 原子更新指定通道的全部指标并刷新该通道单调时钟时间戳
    bool updateChannelMetrics(int index, const QVector<std::pair<QString, float>>& metrics) {
        if (index < 0) {
            qWarning() << "Invalid negative index in updateChannelMetrics:" << index;
            return false;
        }

        QWriteLocker locker(&rwLock);
        bool allWritten = true;
        int writtenCount = 0;
        for (int i = 0; i < metrics.size(); ++i) {
            const QString& name = metrics[i].first;
            float value = metrics[i].second;
            auto it = vectors.find(name);
            if (it == vectors.end()) {
                qWarning() << "Vector with name" << name << "does not exist.";
                allWritten = false;
                continue;
            }
            if (index < it.value().first.size()) {
                it.value().first[index] = value;
                ++writtenCount;
            } else {
                qWarning() << "Index out of bounds in updateChannelMetrics for vector" << name;
                allWritten = false;
            }
        }

        if (writtenCount == 0) {
            return false;
        }

        if (index >= channelStates.size()) {
            channelStates.resize(index + 1);
        }

        const qint64 nowMs = monotonicNowMs();
        if (!channelStates[index].online) {
            qDebug("[RS485] Channel pos=%d online", index);
        }
        channelStates[index].lastUpdateMs = nowMs;
        channelStates[index].online = true;
        return allWritten;
    }

    // 读取元素从指定的 QVector
    float readElement(const QString& name, int index) const {
        QReadLocker locker(&rwLock); // 读取 vectors 容器时需要锁
        auto it = vectors.find(name);
        if (it == vectors.end()) {
            qWarning() << "Vector with name" << name << "does not exist.";
            return 0; // 返回默认值
        }

        QReadLocker vectorLocker(it.value().second); // 读取特定 QVector 时需要读锁
        if (index >= 0 && index < it.value().first.size()) {
            return it.value().first[index];
        } else {
            qWarning() << "Index out of bounds in readElement for vector" << name;
            return 0; // 返回默认值
        }
    }

    // 带通道超时判定的读取：超时后原子清空该通道所有指标并返回 offlineValue
    float readElementIfFresh(const QString& name, int index, qint64 timeoutMs, float offlineValue = 0.0f) {
        if (index < 0) {
            return offlineValue;
        }

        const qint64 nowMs = monotonicNowMs();
        bool needExpire = false;

        {
            QReadLocker locker(&rwLock);
            if (index >= channelStates.size()) {
                return offlineValue;
            }

            const ChannelFreshness& state = channelStates[index];
            if (!state.online || state.lastUpdateMs < 0) {
                return offlineValue;
            }

            const qint64 elapsedMs = nowMs - state.lastUpdateMs;
            if (timeoutMs > 0 && elapsedMs > timeoutMs) {
                needExpire = true;
            } else {
                auto it = vectors.find(name);
                if (it == vectors.end()) {
                    qWarning() << "Vector with name" << name << "does not exist.";
                    return offlineValue;
                }
                QReadLocker vectorLocker(it.value().second);
                if (index < it.value().first.size()) {
                    return it.value().first[index];
                }
                qWarning() << "Index out of bounds in readElementIfFresh for vector" << name;
                return offlineValue;
            }
        }

        if (needExpire) {
            QWriteLocker locker(&rwLock);
            if (index >= channelStates.size()) {
                return offlineValue;
            }

            ChannelFreshness& state = channelStates[index];
            if (!state.online || state.lastUpdateMs < 0) {
                return offlineValue;
            }

            const qint64 recheckNowMs = monotonicNowMs();
            const qint64 elapsedMs = recheckNowMs - state.lastUpdateMs;
            if (timeoutMs > 0 && elapsedMs > timeoutMs) {
                for (auto it = vectors.begin(); it != vectors.end(); ++it) {
                    if (index < it.value().first.size()) {
                        it.value().first[index] = offlineValue;
                    }
                }
                state.online = false;
                state.lastUpdateMs = -1;
                qDebug("[RS485] Channel pos=%d offline (no data for %lld s, timeout=%lld s), cleared cached metrics",
                       index,
                       static_cast<long long>(elapsedMs / 1000),
                       static_cast<long long>(timeoutMs / 1000));
                return offlineValue;
            }

            auto it = vectors.find(name);
            if (it != vectors.end() && index < it.value().first.size()) {
                return it.value().first[index];
            }
        }

        return offlineValue;
    }

    // 获取指定 QVector 的大小
    int size(const QString& name) const {
        QReadLocker locker(&rwLock); // 读取 vectors 容器时需要锁
        auto it = vectors.find(name);
        if (it == vectors.end()) {
            qWarning() << "Vector with name" << name << "does not exist.";
            return 0;
        }

        QReadLocker vectorLocker(it.value().second); // 读取特定 QVector 时需要读锁
        return it.value().first.size();
    }

    // 向指定的 QVector 添加元素
    void append(const QString& name, float value) {
        QReadLocker locker(&rwLock); // 读取 vectors 容器时需要锁
        auto it = vectors.find(name);
        if (it == vectors.end()) {
            qWarning() << "Vector with name" << name << "does not exist.";
            return;
        }

        QWriteLocker vectorLocker(it.value().second); // 修改特定 QVector 时需要写锁
        it.value().first.append(value);
    }

    // 清空指定的 QVector
    void clear(const QString& name) {
        QReadLocker locker(&rwLock); // 读取 vectors 容器时需要锁
        auto it = vectors.find(name);
        if (it == vectors.end()) {
            qWarning() << "Vector with name" << name << "does not exist.";
            return;
        }

        QWriteLocker vectorLocker(it.value().second); // 修改特定 QVector 时需要写锁
        it.value().first.clear();
    }

private:
    struct ChannelFreshness {
        qint64 lastUpdateMs;
        bool online;
        ChannelFreshness() : lastUpdateMs(-1), online(false) {}
    };

    static qint64 monotonicNowMs() {
        return std::chrono::duration_cast<std::chrono::milliseconds>(
                   std::chrono::steady_clock::now().time_since_epoch())
            .count();
    }

    mutable QReadWriteLock rwLock; // 保护整个 vectors 容器与通道活跃状态
    QMap<QString, std::pair<QVector<float>, QReadWriteLock*>> vectors; // 存储 QVector 和其对应的锁
    QVector<ChannelFreshness> channelStates; // 记录每个通道槽位的最后更新时间与在线态
};

#endif // THREADSAFEMULTIVECTOR_H
