/*
 * Copyright (C) 2023 Apple Inc. All rights reserved.
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions
 * are met:
 * 1. Redistributions of source code must retain the above copyright
 *    notice, this list of conditions and the following disclaimer.
 * 2. Redistributions in binary form must reproduce the above copyright
 *    notice, this list of conditions and the following disclaimer in the
 *    documentation and/or other materials provided with the distribution.
 *
 * THIS SOFTWARE IS PROVIDED BY APPLE INC. AND ITS CONTRIBUTORS ``AS IS''
 * AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO,
 * THE IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR
 * PURPOSE ARE DISCLAIMED. IN NO EVENT SHALL APPLE INC. OR ITS CONTRIBUTORS
 * BE LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR
 * CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF
 * SUBSTITUTE GOODS OR SERVICES; LOSS OF USE, DATA, OR PROFITS; OR BUSINESS
 * INTERRUPTION) HOWEVER CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN
 * CONTRACT, STRICT LIABILITY, OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE)
 * ARISING IN ANY WAY OUT OF THE USE OF THIS SOFTWARE, EVEN IF ADVISED OF
 * THE POSSIBILITY OF SUCH DAMAGE.
 */

#include "config.h"
#include "RegionContext.h"

#include "Path.h"
#include <wtf/TZoneMallocInlines.h>

#if USE(SKIA)
#include "SkiaUtilities.h"
WTF_IGNORE_WARNINGS_IN_THIRD_PARTY_CODE_BEGIN
#include <skia/core/SkPath.h>
WTF_IGNORE_WARNINGS_IN_THIRD_PARTY_CODE_END
#endif

namespace WebCore {

WTF_MAKE_TZONE_ALLOCATED_IMPL(RegionContext);

void RegionContext::pushTransform(const AffineTransform& transform)
{
    if (m_transformStack.isEmpty())
        m_transformStack.append(transform);
    else
        m_transformStack.append(m_transformStack.last() * transform);
}

void RegionContext::popTransform()
{
    if (m_transformStack.isEmpty()) {
        ASSERT_NOT_REACHED();
        return;
    }
    m_transformStack.removeLast();
}

void RegionContext::pushClip(const IntRect& clipRect)
{
    auto transformedClip = m_transformStack.isEmpty() ? clipRect : m_transformStack.last().mapRect(clipRect);
    pushClip({ transformedClip, std::nullopt });
}

RegionContext::Clip RegionContext::clipForPath(const Path& path, WindRule windRule) const
{
#if USE(SKIA)
    auto transformedPath = path;
    if (!m_transformStack.isEmpty())
        transformedPath.transform(m_transformStack.last());

    auto bounds = enclosingIntRect(transformedPath.boundingRect());
    if (!m_clipStack.isEmpty())
        bounds.intersect(m_clipStack.last().bounds);
    auto skiaPath = *transformedPath.platformPath();
    skiaPath.setFillType(windRule == WindRule::EvenOdd ? SkPathFillType::kEvenOdd : SkPathFillType::kWinding);
    return { bounds, SkiaUtilities::regionForPath(skiaPath, bounds) };
#else
    UNUSED_PARAM(windRule);
    // FIXME: Approximate paths better.
    auto bounds = enclosingIntRect(path.boundingRect());
    return { m_transformStack.isEmpty() ? bounds : m_transformStack.last().mapRect(bounds), std::nullopt };
#endif
}

void RegionContext::intersect(Clip& clip, const Clip& other)
{
    clip.bounds.intersect(other.bounds);
    if (!clip.shape)
        clip.shape = other.shape;
    else if (other.shape)
        clip.shape->intersect(*other.shape);
}

void RegionContext::pushClip(const Path& path, WindRule windRule)
{
    pushClip(clipForPath(path, windRule));
}

void RegionContext::pushClip(Clip&& clip)
{
    if (!m_clipStack.isEmpty())
        intersect(clip, m_clipStack.last());
    m_clipStack.append(WTF::move(clip));
}

void RegionContext::intersectClip(const Path& path)
{
    if (m_clipStack.isEmpty()) {
        ASSERT_NOT_REACHED();
        return;
    }
    intersect(m_clipStack.last(), clipForPath(path, WindRule::NonZero));
}

void RegionContext::popClip()
{
    if (m_clipStack.isEmpty()) {
        ASSERT_NOT_REACHED();
        return;
    }
    m_clipStack.removeLast();
}

} // namespace WebCore
