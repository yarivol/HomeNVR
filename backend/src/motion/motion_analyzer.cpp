#include "motion_analyzer.hpp"

#include <algorithm>
#include <cmath>
#include <nlohmann/json.hpp>
#include <opencv2/imgproc.hpp>

namespace {
constexpr double kBackgroundRate = 0.03;  // доля нового кадра в фоне: фон обновляется за ~5-10 с
constexpr double kMovingShare = 0.02;     // какая часть силуэта должна меняться, чтобы это было движением

// Ветки и снег качаются вокруг фона туда-обратно, а идущий человек отклоняет
// яркость в одну сторону и уходит. Чем чаще в месте меняется знак отклонения,
// тем выше там порог; память около минуты
constexpr double kSwayRate = 0.01;
constexpr double kSwayGain = 10;
constexpr int kSwaySpread = 9;  // листья двигаются: шумной считаем и окрестность

// Наименьший объект, доля кадра. Шкала логарифмическая: на середине 0.45 %,
// это человек в 10-15 м от камеры. При прежних 1.25 % он не замечался
constexpr double kAreaLow = 0.02, kAreaHigh = 0.001;

cv::Rect to_rect(const MotionZone& z) {
    return {static_cast<int>(z.x * MotionAnalyzer::kWidth), static_cast<int>(z.y * MotionAnalyzer::kHeight),
            static_cast<int>(z.w * MotionAnalyzer::kWidth), static_cast<int>(z.h * MotionAnalyzer::kHeight)};
}
}  // namespace

std::vector<MotionZone> parse_zones(const std::string& json) {
    std::vector<MotionZone> out;
    try {
        for (const auto& z : nlohmann::json::parse(json))
            out.push_back({z.value("x", 0.0), z.value("y", 0.0), z.value("w", 1.0), z.value("h", 1.0)});
    } catch (const nlohmann::json::exception&) {
    }
    return out;
}

MotionAnalyzer::MotionAnalyzer(double sensitivity)
    : diff_threshold_(static_cast<int>(35 - sensitivity * 25)),  // 10..35
      min_area_(kAreaLow * std::pow(kAreaHigh / kAreaLow, sensitivity)) {}

void MotionAnalyzer::set_zones(std::vector<MotionZone> detect, std::vector<MotionZone> ignore) {
    detect_ = std::move(detect);
    ignore_ = std::move(ignore);
}

// Порог для каждого пикселя: базовый, поднятый там, где картинка всё время качается
cv::Mat MotionAnalyzer::pixel_threshold(const cv::Mat& gray, const cv::Mat& background) {
    if (side_.empty()) {
        side_ = cv::Mat::zeros(gray.size(), CV_8S);
        sway_ = cv::Mat::zeros(gray.size(), CV_32F);
    }
    const int dead_zone = std::max(4, diff_threshold_ / 2);  // шум матрицы не считаем
    for (int y = 0; y < gray.rows; ++y) {
        const auto* g = gray.ptr<uchar>(y);
        const auto* b = background.ptr<uchar>(y);
        auto* side = side_.ptr<schar>(y);
        auto* sway = sway_.ptr<float>(y);
        for (int x = 0; x < gray.cols; ++x) {
            const int d = g[x] - b[x];
            const schar now = d > dead_zone ? 1 : d < -dead_zone ? -1 : side[x];
            const bool flipped = now && side[x] && now != side[x];
            side[x] = now;
            sway[x] += static_cast<float>(kSwayRate) * ((flipped ? 1.f : 0.f) - sway[x]);
        }
    }
    cv::Mat around, limit;
    cv::blur(sway_, around, {kSwaySpread, kSwaySpread});
    around.convertTo(limit, CV_8U, kSwayGain * diff_threshold_, diff_threshold_);
    return limit;
}

double MotionAnalyzer::feed(const cv::Mat& frame) {
    cv::Mat gray;
    cv::GaussianBlur(frame, gray, {5, 5}, 0);
    if (prev_.empty()) {
        prev_ = gray;
        gray.convertTo(background_, CV_32F);
        return 0;
    }

    // Разница с фоном даёт силуэт объекта целиком. Разница соседних
    // кадров — только узкие полоски по его краям: спокойно идущий
    // человек не набирал порог площади и не замечался. Она нужна как
    // второе условие: припаркованная машина или включённый свет от
    // фона отличаются, но не движутся
    cv::Mat diff, thresh, moving, background8;
    background_.convertTo(background8, CV_8U);
    cv::absdiff(gray, background8, diff);
    thresh = diff > pixel_threshold(gray, background8);
    cv::morphologyEx(thresh, thresh, cv::MORPH_OPEN, cv::getStructuringElement(cv::MORPH_RECT, {3, 3}));
    cv::absdiff(gray, prev_, diff);
    cv::threshold(diff, moving, diff_threshold_, 255, cv::THRESH_BINARY);
    prev_ = gray;
    cv::accumulateWeighted(gray, background_, kBackgroundRate);

    for (const auto& z : ignore_) {
        cv::rectangle(thresh, to_rect(z), 0, cv::FILLED);
        cv::rectangle(moving, to_rect(z), 0, cv::FILLED);
    }

    std::vector<std::vector<cv::Point>> contours;
    cv::findContours(thresh, contours, cv::RETR_EXTERNAL, cv::CHAIN_APPROX_SIMPLE);

    double motion_area = 0;
    for (const auto& c : contours) {
        const double area = cv::contourArea(c);
        if (area < min_area_ * kWidth * kHeight) continue;
        const cv::Rect box = cv::boundingRect(c);
        if (cv::countNonZero(moving(box)) < area * kMovingShare) continue;
        // если заданы зоны детекции — контур должен пересекать хотя бы одну
        if (!detect_.empty() && std::none_of(detect_.begin(), detect_.end(), [&](const MotionZone& z) {
                return (box & to_rect(z)).area() > 0;
            }))
            continue;
        motion_area += area;
    }
    return motion_area / (kWidth * kHeight);
}
