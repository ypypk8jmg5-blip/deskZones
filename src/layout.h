#pragma once
// 구역 자동 정렬의 배치 계산. Windows 와 무관해 따로 시험한다.
#include <algorithm>
#include <cstdlib>
#include <vector>

namespace layout {

struct Box {
    int x = 0, y = 0, w = 0, h = 0;
};
enum class Mode {
    Right,  // 기본 크기로 오른쪽 위부터 세로로
    Left,   // 기본 크기로 아이콘 자리 바로 옆 왼쪽 위부터 세로로
    Grid3,  // 3x3 칸에 왼쪽 위부터 가로로. 칸이 모자라면 줄을 늘린다.
    Grid4,  // 4x4 칸에 같은 방식으로
    Fill,   // 바탕화면 아이콘 자리를 뺀 화면 전체를 고르게
};

// scale 은 화면 배율(%). 왼쪽에는 바탕화면 아이콘이 놓일 자리를 남긴다.
inline std::vector<Box> Arrange(Box area, int count, int scale, Mode mode) {
    std::vector<Box> out;
    if (count <= 0) return out;
    auto px = [&](int v) { return v * scale / 100; };
    const int gap = px(12), minW = px(180), minH = px(120), prefW = px(380), prefH = px(280);
    const int icons = std::min(px(200), area.w / 5);
    const int left = area.x + icons, width = area.w - icons, height = area.h;
    auto cellW = [&](int cols) { return (width - gap * (cols + 1)) / cols; };
    auto cellH = [&](int rows) { return (height - gap * (rows + 1)) / rows; };
    const bool columns = mode == Mode::Right || mode == Mode::Left;
    auto up = [](int a, int b) { return (a + b - 1) / b; };

    // 가능한 격자 중 원하는 모양에 가장 가까운 것을 고른다.
    int cols = 1;
    long long best = -1;
    for (int c = 1; c <= count; ++c) {
        int w = cellW(c), h = cellH(up(count, c));
        long long cost;
        if (columns) {
            w = std::min(w, prefW);
            h = std::min(h, prefH);
            // 기본 크기보다 작아지는 만큼 손해이고, 같으면 열이 적은 쪽(바탕화면을 덜 가리는 쪽)
            cost = (prefW - w) * 100LL / prefW + (prefH - h) * 100LL / prefH;
        } else {
            cost = std::llabs(w * 100LL / std::max(h, 1) - 140);  // 가로세로 1.4:1
            cost += (up(count, c) * c - count) * 10LL;             // 빈칸
        }
        if (w < minW || h < minH) cost += 1000000 + std::max(minW - w, 0) + std::max(minH - h, 0);
        if (best < 0 || cost < best) {
            best = cost;
            cols = c;
        }
    }
    const int grid = mode == Mode::Grid3 ? 3 : mode == Mode::Grid4 ? 4 : 0;
    if (grid) {
        cols = grid;
        // 줄이 많아 너무 얇아지면 열을 늘린다.
        while (up(count, cols) > grid && cellH(up(count, cols)) < minH && cellW(cols + 1) >= minW) ++cols;
    }
    const int rows = std::max(grid, up(count, cols));
    int w = std::max(cellW(cols), 1), h = std::max(cellH(rows), 1);
    if (columns) {
        w = std::min(w, prefW);
        h = std::min(h, prefH);
    }
    for (int i = 0; i < count; ++i) {
        const int col = columns ? i / rows : i % cols, row = columns ? i % rows : i / cols;
        const int x = mode == Mode::Right ? area.x + area.w - (col + 1) * (w + gap) : left + gap + col * (w + gap);
        out.push_back({x, area.y + gap + row * (h + gap), w, h});
    }
    return out;
}

}  // namespace layout
