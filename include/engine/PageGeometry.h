#pragma once

#include <array>
#include <algorithm>
#include <cmath>
#include <cstddef>

namespace pdf {

struct PagePoint {
    double x{0.0};
    double y{0.0};
};

struct PageRect {
    double left{0.0};
    double bottom{0.0};
    double right{0.0};
    double top{0.0};
};

using PageQuad = std::array<PagePoint, 4>;

struct PageGeometry {
    double left{0.0};
    double bottom{0.0};
    double right{612.0};
    double top{792.0};
    double mediaLeft{0.0};
    double mediaBottom{0.0};
    double mediaRight{612.0};
    double mediaTop{792.0};
    int rotation{0};
    bool isPlaceholder{false};
    bool hasExplicitCrop{false};
    bool mediaBoxUnresolved{false};

    double widthPoints() const noexcept { return right - left; }
    double heightPoints() const noexcept { return top - bottom; }
    double displayWidthPoints() const noexcept {
        return (rotation == 1 || rotation == 3) ? heightPoints() : widthPoints();
    }
    double displayHeightPoints() const noexcept {
        return (rotation == 1 || rotation == 3) ? widthPoints() : heightPoints();
    }

    bool isValid() const noexcept {
        constexpr double kMaxCoordinate = 1.0e7;
        constexpr double kMaxExtent = 1.0e6;
        const double values[] = {left, bottom, right, top, mediaLeft, mediaBottom, mediaRight, mediaTop};
        for (double value : values) {
            if (!std::isfinite(value) || std::abs(value) > kMaxCoordinate) {
                return false;
            }
        }
        return rotation >= 0 && rotation <= 3 &&
               right > left && top > bottom &&
               mediaRight > mediaLeft && mediaTop > mediaBottom &&
               widthPoints() <= kMaxExtent && heightPoints() <= kMaxExtent &&
               mediaRight - mediaLeft <= kMaxExtent && mediaTop - mediaBottom <= kMaxExtent &&
               left >= mediaLeft && bottom >= mediaBottom &&
               right <= mediaRight && top <= mediaTop;
    }
};

inline PageGeometry placeholderPageGeometry(double width = 612.0, double height = 792.0) noexcept {
    constexpr double kMaxExtent = 1.0e6;
    PageGeometry geometry;
    if (std::isfinite(width) && std::isfinite(height) &&
        width > 0.0 && height > 0.0 &&
        width <= kMaxExtent && height <= kMaxExtent) {
        geometry.right = geometry.mediaRight = width;
        geometry.top = geometry.mediaTop = height;
    }
    geometry.isPlaceholder = true;
    return geometry;
}

inline bool displayToUser(const PageGeometry& geometry, PagePoint display, PagePoint& user) noexcept {
    if (!geometry.isValid() || !std::isfinite(display.x) || !std::isfinite(display.y)) {
        return false;
    }
    switch (geometry.rotation) {
        case 1:
            user = {geometry.left + display.y, geometry.bottom + display.x};
            break;
        case 2:
            user = {geometry.right - display.x, geometry.bottom + display.y};
            break;
        case 3:
            user = {geometry.right - display.y, geometry.top - display.x};
            break;
        default:
            user = {geometry.left + display.x, geometry.top - display.y};
            break;
    }
    return std::isfinite(user.x) && std::isfinite(user.y);
}

inline bool userToDisplay(const PageGeometry& geometry, PagePoint user, PagePoint& display) noexcept {
    if (!geometry.isValid() || !std::isfinite(user.x) || !std::isfinite(user.y)) {
        return false;
    }
    switch (geometry.rotation) {
        case 1:
            display = {user.y - geometry.bottom, user.x - geometry.left};
            break;
        case 2:
            display = {geometry.right - user.x, user.y - geometry.bottom};
            break;
        case 3:
            display = {geometry.top - user.y, geometry.right - user.x};
            break;
        default:
            display = {user.x - geometry.left, geometry.top - user.y};
            break;
    }
    return std::isfinite(display.x) && std::isfinite(display.y);
}

inline bool displayToUser(const PageGeometry& geometry, const PageRect& display, PageRect& user) noexcept {
    const PagePoint corners[] = {
        {display.left, display.bottom}, {display.left, display.top},
        {display.right, display.bottom}, {display.right, display.top}
    };
    PagePoint converted[4];
    for (int i = 0; i < 4; ++i) {
        if (!displayToUser(geometry, corners[i], converted[i])) {
            return false;
        }
    }
    user.left = user.right = converted[0].x;
    user.bottom = user.top = converted[0].y;
    for (const auto& point : converted) {
        user.left = std::min(user.left, point.x);
        user.right = std::max(user.right, point.x);
        user.bottom = std::min(user.bottom, point.y);
        user.top = std::max(user.top, point.y);
    }
    return true;
}

inline bool userToDisplay(const PageGeometry& geometry, const PageRect& user, PageRect& display) noexcept {
    const PagePoint corners[] = {
        {user.left, user.bottom}, {user.left, user.top},
        {user.right, user.bottom}, {user.right, user.top}
    };
    PagePoint converted[4];
    for (int i = 0; i < 4; ++i) {
        if (!userToDisplay(geometry, corners[i], converted[i])) {
            return false;
        }
    }
    display.left = display.right = converted[0].x;
    display.bottom = display.top = converted[0].y;
    for (const auto& point : converted) {
        display.left = std::min(display.left, point.x);
        display.right = std::max(display.right, point.x);
        display.bottom = std::max(display.bottom, point.y);
        display.top = std::min(display.top, point.y);
    }
    return true;
}

inline bool rotateDisplayPointForView(const PageGeometry& geometry, PagePoint display,
                                      int viewRotation, PagePoint& rotatedDisplay) noexcept {
    if (viewRotation % 90 != 0) {
        return false;
    }
    PagePoint user;
    if (!displayToUser(geometry, display, user)) {
        return false;
    }
    PageGeometry rotatedGeometry = geometry;
    rotatedGeometry.rotation = (geometry.rotation + ((viewRotation / 90 % 4) + 4) % 4) % 4;
    return userToDisplay(rotatedGeometry, user, rotatedDisplay);
}

inline bool unrotateDisplayPointForView(const PageGeometry& geometry, PagePoint rotatedDisplay,
                                        int viewRotation, PagePoint& display) noexcept {
    if (viewRotation % 90 != 0) {
        return false;
    }
    PageGeometry rotatedGeometry = geometry;
    rotatedGeometry.rotation = (geometry.rotation + ((viewRotation / 90 % 4) + 4) % 4) % 4;
    PagePoint user;
    return displayToUser(rotatedGeometry, rotatedDisplay, user) &&
           userToDisplay(geometry, user, display);
}

inline bool rotateDisplayRectForView(const PageGeometry& geometry, const PageRect& display,
                                     int viewRotation, PageRect& rotatedDisplay) noexcept {
    if (viewRotation % 90 != 0) {
        return false;
    }
    PageRect user;
    if (!displayToUser(geometry, display, user)) {
        return false;
    }
    PageGeometry rotatedGeometry = geometry;
    rotatedGeometry.rotation = (geometry.rotation + ((viewRotation / 90 % 4) + 4) % 4) % 4;
    return userToDisplay(rotatedGeometry, user, rotatedDisplay);
}

inline bool displayToUser(const PageGeometry& geometry, const PageQuad& display, PageQuad& user) noexcept {
    for (size_t i = 0; i < display.size(); ++i) {
        if (!displayToUser(geometry, display[i], user[i])) {
            return false;
        }
    }
    return true;
}

inline bool userToDisplay(const PageGeometry& geometry, const PageQuad& user, PageQuad& display) noexcept {
    for (size_t i = 0; i < user.size(); ++i) {
        if (!userToDisplay(geometry, user[i], display[i])) {
            return false;
        }
    }
    return true;
}

} // namespace pdf
