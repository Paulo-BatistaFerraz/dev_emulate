#pragma once
#include <cstddef>
// Allocate memory backed by 2MB huge pages (Linux: MAP_HUGETLB).
void* allocHugePages(std::size_t size) noexcept;
void  freeHugePages(void* ptr, std::size_t size) noexcept;
