#include "../src/layout.h"
#include <cstdio>
using namespace layout;
int main() {
    int bad = 0, checked = 0;
    const int sizes[][2] = {{1280, 680}, {1366, 728}, {1920, 1040}, {2560, 1400}, {3840, 2100}, {1080, 1880}, {2880, 1760}};
    for (auto& s : sizes) for (int scale : {100, 125, 150, 200}) for (int n = 0; n <= 20; ++n) for (Mode m : {Mode::Right, Mode::Left, Mode::Grid3, Mode::Grid4, Mode::Fill}) for (int ox : {0, -1920}) {
        const Box a{ox, 30, s[0], s[1]};
        const auto r = Arrange(a, n, scale, m);
        ++checked;
        bool ok = int(r.size()) == n, small = false;
        for (size_t i = 0; i < r.size(); ++i) {
            ok &= r[i].x >= a.x && r[i].y >= a.y && r[i].x + r[i].w <= a.x + a.w && r[i].y + r[i].h <= a.y + a.h;
            ok &= r[i].x >= a.x + std::min(200 * scale / 100, a.w / 5);  // 아이콘 자리
            small |= r[i].w < 180 * scale / 100 || r[i].h < 120 * scale / 100;
            for (size_t j = 0; j < i; ++j)
                ok &= r[i].x >= r[j].x + r[j].w || r[j].x >= r[i].x + r[i].w || r[i].y >= r[j].y + r[j].h || r[j].y >= r[i].y + r[i].h;
        }
        const int g = m == Mode::Grid3 ? 3 : m == Mode::Grid4 ? 4 : 0;
        if (g && n && n <= g * g) {  // 개수와 상관없이 칸 크기가 같고, 한 줄에 g 개씩 놓인다.
            const auto full = Arrange(a, g * g, scale, m);
            ok &= r[0].w == full[0].w && r[0].h == full[0].h;
            if (n > g) ok &= r[g].x == r[0].x && r[g].y > r[0].y && r[g - 1].y == r[0].y;
        }
        if (!ok) { ++bad; std::printf("FAIL %dx%d %d%% n=%d mode=%d\n", s[0], s[1], scale, n, int(m)); }
        // 창 최소 크기보다 작아지면 실제로는 겹친다. 논리 해상도가 충분한 화면에서는 없어야 한다.
        if (small) { const bool enough = s[0] * 100 / scale >= 1280 && s[1] * 100 / scale >= 680; if (enough) { ++bad; std::printf("FAIL too small %dx%d %d%% n=%d mode=%d\n", s[0], s[1], scale, n, int(m)); } }
    }
    std::printf("%d layouts, %d failed\n", checked, bad);
    return bad != 0;
}
