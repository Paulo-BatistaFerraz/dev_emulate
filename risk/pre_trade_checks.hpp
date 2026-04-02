#pragma once
#include "../interfaces/i_risk_check.hpp"
class NotionalCheck final : public IRiskCheck {
public:
    explicit NotionalCheck(double max_notional) : max_notional_(max_notional) {}
    RiskResult  check(const IOrder& o, const RiskContext& ctx) noexcept override;
    const char* name() const noexcept override { return "NotionalCheck"; }
private:
    double max_notional_;
};
class OrderRateCheck final : public IRiskCheck {
public:
    explicit OrderRateCheck(uint32_t max_per_sec) : max_per_sec_(max_per_sec) {}
    RiskResult  check(const IOrder& o, const RiskContext& ctx) noexcept override;
    const char* name() const noexcept override { return "OrderRateCheck"; }
private:
    uint32_t max_per_sec_;
};
