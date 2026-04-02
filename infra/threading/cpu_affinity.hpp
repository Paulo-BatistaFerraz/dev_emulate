#pragma once
bool pinThreadToCore(int core_id) noexcept;
int  getCurrentCore() noexcept;
