#pragma once

#include <QObject>

#include "util/singleton.h"

class DateFormatChangedBroadcaster
        : public QObject,
          public Singleton<DateFormatChangedBroadcaster> {
    Q_OBJECT
  public:
  signals:
    void dateFormatChanged();

  protected:
    DateFormatChangedBroadcaster();
    ~DateFormatChangedBroadcaster() override = default;
    friend class Singleton<DateFormatChangedBroadcaster>;
};

#ifdef __STEM__
class StemCacheChangedBroadcaster
        : public QObject,
          public Singleton<StemCacheChangedBroadcaster> {
    Q_OBJECT
  public:
    static StemCacheChangedBroadcaster* ensureInstance();

  signals:
    void diskStemCacheChanged();

  protected:
    StemCacheChangedBroadcaster();
    ~StemCacheChangedBroadcaster() override = default;
    friend class Singleton<StemCacheChangedBroadcaster>;
};
#endif
