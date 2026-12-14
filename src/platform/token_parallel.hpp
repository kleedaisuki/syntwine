#pragma once

// An arbitrary slice must not acquire a different last match at its new EOF.
// In particular, whitespace runs and punctuation that absorbs LF cannot be
// split just because the next byte happens to start a new line.
inline bool
token_cut(TokenTag left, TokenTag right, char32_t first) noexcept {
    if (left == TokenTag::blank || left == TokenTag::line)
        return false;
    if (right == TokenTag::blank)
        return true;
    if (left == TokenTag::number || right == TokenTag::number)
        return left != right;
    return left <= TokenTag::dual
           && (right == TokenTag::line || (right == TokenTag::other && first != '\''));
}

inline std::size_t
find_cut(std::string_view input, std::size_t start) noexcept {
    // Targets are at least one full grain from EOF. A short search can omit
    // a cut but must never split a scalar or an unbroken regex match.
    const auto* base = reinterpret_cast<const unsigned char*>(input.data());
    auto* p = base + start;
    const auto* end = p + 128;
    while ((*p & 0xc0) == 0x80)
        ++p;
    auto left = token_scan::read(p);
    for (p += left.width; p < end; p += left.width) {
        const auto right = token_scan::read(p);
        if (token_cut(left.tag, right.tag, *p))
            return static_cast<std::size_t>(p - base);
        left = right;
    }
    return 0;
}

inline bool
likely_periodic(std::string_view input) noexcept {
    // This is a scheduling hint only. The serial counter still verifies all
    // repeated ranges with their required right context.
    constexpr std::size_t sample = 64;
    const auto at = input.substr(1, 2048).find(input.substr(0, sample));
    if (at == input.npos)
        return false;
    auto repeats = [&](std::size_t i) {
        return input.substr(i, sample) == input.substr(i % (at + 1), sample);
    };
    return repeats(input.size() / 2) && repeats(input.size() - sample);
}

template <class Count>
std::size_t
count_parallel(std::string_view input, Count single) {
    if (input.size() < 4096 || (input.size() < 16384 && !detail::pool_ready()))
        return single(input);
    const auto lanes = detail::parallelism();
    if (lanes < 2 || likely_periodic(input))
        return single(input);

    constexpr unsigned slices = 6;
    constexpr unsigned capacity = detail::dispatch::max_lanes * slices;
    std::array<std::size_t, capacity + 1> offsets;
    unsigned size = 0;
    offsets[0] = 0;
    // Keep at least 128 bytes of scan room plus the trailing UTF-8 scalar.
    // The finer grid uses spare lanes on medium input and saturates first.
    const auto short_jobs = std::min<std::size_t>(lanes * 3, input.size() / 224);
    const auto long_jobs = std::min<std::size_t>(lanes * slices, input.size() / 768);
    const auto desired = std::max(short_jobs, long_jobs);
    const auto step = input.size() / desired;
    for (unsigned i = 1; i < desired; ++i)
        if (const auto cut = find_cut(input, i * step))
            offsets[++size] = cut;
    if (!size)
        return single(input);
    offsets[++size] = input.size();

    std::array<std::size_t, capacity> results;
    detail::parallel_for(size, [&](unsigned i) {
        const auto first = offsets[i];
        results[i] = single(input.substr(first, offsets[i + 1] - first));
    });
    std::size_t count = 0;
    for (unsigned i = 0; i < size; ++i)
        count += results[i];
    return count;
}
