#pragma once
// Анализ кадра для детектора движения (ТЗ §21): только OpenCV, без RTSP и БД,
// поэтому его можно гонять на обычных видеофайлах и в тестах.
#include <opencv2/core.hpp>

#include <string>
#include <vector>

// Зона: прямоугольник в долях кадра (0..1)
struct MotionZone {
    double x, y, w, h;
};

// JSON-массив [{x,y,w,h}]; битая настройка — работаем без зон
std::vector<MotionZone> parse_zones(const std::string& json);

class MotionAnalyzer {
public:
    static constexpr int kWidth = 320;  // анализ на уменьшенном кадре (ТЗ §60)
    static constexpr int kHeight = 180;

    // sensitivity 0..1, 1 — самый чувствительный (ТЗ §22)
    explicit MotionAnalyzer(double sensitivity);

    void set_zones(std::vector<MotionZone> detect, std::vector<MotionZone> ignore);

    // Серый кадр kWidth x kHeight -> доля кадра, занятая движением (0..1)
    double feed(const cv::Mat& gray);

    double start_score() const { return min_area_; }        // выше — движение началось
    double stop_score() const { return min_area_ * 0.3; }  // ниже — тишина

private:
    cv::Mat pixel_threshold(const cv::Mat& gray, const cv::Mat& background);

    int diff_threshold_;
    double min_area_;  // доля кадра
    std::vector<MotionZone> detect_, ignore_;
    cv::Mat prev_;
    cv::Mat background_;  // усреднённая сцена без движения (CV_32F)
    cv::Mat side_, sway_;  // в какую сторону от фона ушёл пиксель и как часто меняет сторону
};
