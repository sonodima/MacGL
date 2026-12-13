#include "chrono"
#include <mach/mach_time.h>
#include <sys/time.h>

_LIBCPP_BEGIN_NAMESPACE_STD

namespace chrono
{

const bool system_clock::is_steady;

system_clock::time_point system_clock::now() _NOEXCEPT
{
    timeval tv;
    gettimeofday(&tv, nullptr);
    return time_point(seconds(tv.tv_sec) + microseconds(tv.tv_usec));
}

time_t system_clock::to_time_t(const time_point &t) _NOEXCEPT
{
    return time_t(duration_cast<seconds>(t.time_since_epoch()).count());
}

system_clock::time_point system_clock::from_time_t(time_t t) _NOEXCEPT
{
    return system_clock::time_point(seconds(t));
}

const bool steady_clock::is_steady;

steady_clock::time_point steady_clock::now() _NOEXCEPT
{
    static mach_timebase_info_data_t timebase = [] {
        mach_timebase_info_data_t info;
        mach_timebase_info(&info);
        return info;
    }();
    uint64_t ticks = mach_absolute_time();
    return time_point(nanoseconds(ticks * timebase.numer / timebase.denom));
}

}

_LIBCPP_END_NAMESPACE_STD
