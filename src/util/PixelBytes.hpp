#pragma once

#include <new>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>

static inline size_t PixelCount( size_t width, size_t height )
{
    return width * height;
}

static inline size_t PixelChannelCount( size_t width, size_t height, size_t channels = 4 )
{
    return PixelCount( width, height ) * channels;
}

template<typename T>
static inline T* PixelAlloc( size_t width, size_t height, size_t channels = 4 )
{
    if( width && height && channels && height > SIZE_MAX / width / channels )
    {
        throw std::bad_alloc();
    }
    const auto size = PixelChannelCount( width, height, channels );
    return new T[size];
}

template<typename T>
[[nodiscard]] static inline T* PixelAllocUninitialized( size_t width, size_t height, size_t channels = 4 )
{
    if( width && height && channels && height > SIZE_MAX / width / channels )
    {
        throw std::bad_alloc();
    }
    const auto size = PixelChannelCount( width, height, channels );
    if( size > SIZE_MAX / sizeof( T ) )
    {
        throw std::bad_alloc();
    }
    const auto bytes = size * sizeof( T );
    auto ptr = static_cast<T*>( malloc( bytes ) );
    if( !ptr && bytes ) throw std::bad_alloc();
    return ptr;
}
