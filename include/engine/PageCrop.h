#pragma once

#include "engine/PageGeometry.h"

#include <cmath>

namespace pdf {

namespace detail {

inline bool validateCropBoxBasics(const PageRect& crop, const PageGeometry& geometry) noexcept {
    const double values[] = {crop.left, crop.bottom, crop.right, crop.top};
    for (double value : values) {
        if (!std::isfinite(value) || std::abs(value) > 1.0e7) {
            return false;
        }
    }
    if (!geometry.isValid() || geometry.isPlaceholder) {
        return false;
    }
    return crop.right > crop.left && crop.top > crop.bottom &&
           crop.right - crop.left >= 1.0 && crop.top - crop.bottom >= 1.0;
}

} // namespace detail

inline bool validateCropBoxInMediaBox(const PageRect& crop, const PageGeometry& geometry) noexcept {
    if (geometry.mediaBoxUnresolved || !detail::validateCropBoxBasics(crop, geometry)) {
        return false;
    }
    return crop.left >= geometry.mediaLeft && crop.bottom >= geometry.mediaBottom &&
           crop.right <= geometry.mediaRight && crop.top <= geometry.mediaTop;
}

inline bool validateCropBox(const PageRect& crop, const PageGeometry& geometry) noexcept {
    return detail::validateCropBoxBasics(crop, geometry) &&
           crop.left >= geometry.mediaLeft && crop.bottom >= geometry.mediaBottom &&
           crop.right <= geometry.mediaRight && crop.top <= geometry.mediaTop &&
           crop.left >= geometry.left && crop.bottom >= geometry.bottom &&
           crop.right <= geometry.right && crop.top <= geometry.top;
}

inline bool displayRectToCropBox(const PageGeometry& geometry, PageRect display,
                                 PageRect& crop) noexcept {
    if (!geometry.isValid() || geometry.isPlaceholder) {
        return false;
    }
    const double values[] = {display.left, display.bottom, display.right, display.top};
    for (double value : values) {
        if (!std::isfinite(value) || std::abs(value) > 1.0e7) {
            return false;
        }
    }
    const double left = std::min(display.left, display.right);
    const double right = std::max(display.left, display.right);
    const double top = std::min(display.bottom, display.top);
    const double bottom = std::max(display.bottom, display.top);
    const double dispW = geometry.displayWidthPoints();
    const double dispH = geometry.displayHeightPoints();
    constexpr double kBoundaryEps = 1.0e-6;
    if (left < -kBoundaryEps || top < -kBoundaryEps ||
        right > dispW + kBoundaryEps || bottom > dispH + kBoundaryEps) {
        return false;
    }
    const PagePoint corners[] = {
        {std::clamp(left, 0.0, dispW), std::clamp(top, 0.0, dispH)},
        {std::clamp(left, 0.0, dispW), std::clamp(bottom, 0.0, dispH)},
        {std::clamp(right, 0.0, dispW), std::clamp(top, 0.0, dispH)},
        {std::clamp(right, 0.0, dispW), std::clamp(bottom, 0.0, dispH)}
    };
    PagePoint converted[4];
    for (size_t i = 0; i < 4; ++i) {
        if (!displayToUser(geometry, corners[i], converted[i])) {
            return false;
        }
    }
    crop.left = crop.right = converted[0].x;
    crop.bottom = crop.top = converted[0].y;
    for (const PagePoint& point : converted) {
        crop.left = std::min(crop.left, point.x);
        crop.right = std::max(crop.right, point.x);
        crop.bottom = std::min(crop.bottom, point.y);
        crop.top = std::max(crop.top, point.y);
    }
    if (crop.left < geometry.left && crop.left >= geometry.left - kBoundaryEps) {
        crop.left = geometry.left;
    }
    if (crop.bottom < geometry.bottom && crop.bottom >= geometry.bottom - kBoundaryEps) {
        crop.bottom = geometry.bottom;
    }
    if (crop.right > geometry.right && crop.right <= geometry.right + kBoundaryEps) {
        crop.right = geometry.right;
    }
    if (crop.top > geometry.top && crop.top <= geometry.top + kBoundaryEps) {
        crop.top = geometry.top;
    }
    return validateCropBox(crop, geometry);
}

inline bool cropBoxToDisplayRect(const PageGeometry& geometry, const PageRect& crop,
                                 PageRect& display) noexcept {
    if (!validateCropBox(crop, geometry)) {
        return false;
    }
    const PagePoint corners[] = {
        {crop.left, crop.bottom}, {crop.left, crop.top},
        {crop.right, crop.bottom}, {crop.right, crop.top}
    };
    PagePoint converted[4];
    for (size_t i = 0; i < 4; ++i) {
        if (!userToDisplay(geometry, corners[i], converted[i])) {
            return false;
        }
    }
    display.left = display.right = converted[0].x;
    display.bottom = display.top = converted[0].y;
    for (const PagePoint& point : converted) {
        display.left = std::min(display.left, point.x);
        display.right = std::max(display.right, point.x);
        display.bottom = std::min(display.bottom, point.y);
        display.top = std::max(display.top, point.y);
    }
    return true;
}

inline bool resetCropToMediaBox(const PageGeometry& geometry, PageRect& crop) noexcept {
    if (!geometry.isValid() || geometry.isPlaceholder || geometry.mediaBoxUnresolved) {
        return false;
    }
    crop = {geometry.mediaLeft, geometry.mediaBottom,
            geometry.mediaRight, geometry.mediaTop};
    return true;
}

} // namespace pdf
