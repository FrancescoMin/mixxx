#include "library/dateformatbroadcaster.h"

#include "moc_dateformatbroadcaster.cpp"

DateFormatChangedBroadcaster::DateFormatChangedBroadcaster() {
}

#ifdef __STEM__
StemCacheChangedBroadcaster::StemCacheChangedBroadcaster() {
}

// static
StemCacheChangedBroadcaster* StemCacheChangedBroadcaster::ensureInstance() {
    if (!isCreated()) {
        createInstance();
    }
    return instance();
}
#endif
