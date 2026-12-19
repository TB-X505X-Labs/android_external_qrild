// SPDX-License-Identifier: Apache-2.0
#include <android/log.h>

#include <chrono>

#include "data.h"

#define ALOGI(...) __android_log_print(ANDROID_LOG_INFO, "qrild-data", __VA_ARGS__)

namespace radio = ::aidl::android::hardware::radio;
namespace data = radio::data;

using radio::RadioIndicationType;

static constexpr int32_t kActive = 2;

RadioData::RadioData() {
    for (int i = 0; i < kMaxCalls; i++) data_call_init(&mCalls[i], i);
    mMonitor = std::thread(&RadioData::monitor, this);
    mMonitor.detach();
}

static data::SetupDataCallResult makeResult(const data_call& c) {
    data::SetupDataCallResult r;
    r.cause = data::DataCallFailCause::NONE;
    r.suggestedRetryTime = -1;
    r.cid = c.channel;
    r.active = kActive;
    bool v4 = c.v4.sock >= 0, v6 = c.v6.sock >= 0;
    r.type = v4 && v6 ? data::PdpProtocolType::IPV4V6
             : v6     ? data::PdpProtocolType::IPV6
                      : data::PdpProtocolType::IP;
    r.ifname = "wwan" + std::to_string(c.channel);
    for (const data_family* f : {&c.v4, &c.v6}) {
        if (f->sock < 0) continue;
        data::LinkAddress a;
        a.address = f->address;
        a.addressProperties = 0;
        a.deprecationTime = INT64_MAX;
        a.expirationTime = INT64_MAX;
        r.addresses.push_back(a);
        if (f->gateway[0]) r.gateways.push_back(f->gateway);
        for (const char* d : {f->dns[0], f->dns[1]})
            if (d[0]) r.dnses.push_back(d);
    }
    r.mtuV4 = v4 ? c.v4.mtu : 0;
    r.mtuV6 = v6 ? c.v6.mtu : 0;
    return r;
}

std::vector<data::SetupDataCallResult> RadioData::callList() {
    std::vector<data::SetupDataCallResult> list;
    for (const data_call& c : mCalls)
        if (c.active) list.push_back(makeResult(c));
    return list;
}

void RadioData::monitor() {
    for (;;) {
        std::this_thread::sleep_for(std::chrono::seconds(2));
        std::vector<data::SetupDataCallResult> list;
        bool changed = false;
        {
            std::lock_guard<std::mutex> lock(mLock);
            for (data_call& c : mCalls)
                if (c.active) changed |= data_call_poll(&c);
            if (changed) list = callList();
        }
        if (changed && mInd) mInd->dataCallListChanged(RadioIndicationType::UNSOLICITED, list);
    }
}

void RadioData::onResponseFunctionsSet() {
    std::vector<data::SetupDataCallResult> list;
    {
        std::lock_guard<std::mutex> lock(mLock);
        list = callList();
    }
    if (mInd) mInd->dataCallListChanged(RadioIndicationType::UNSOLICITED, list);
}

::ndk::ScopedAStatus RadioData::setupDataCall(
        int32_t in_serial, radio::AccessNetwork, const data::DataProfileInfo& in_dataProfileInfo,
        bool, data::DataRequestReason, const std::vector<data::LinkAddress>&,
        const std::vector<std::string>&, int32_t, const std::optional<data::SliceInfo>&, bool) {
    const data::DataProfileInfo& p = in_dataProfileInfo;
    data::SetupDataCallResult result;
    result.cause = data::DataCallFailCause::ERROR_UNSPECIFIED;
    result.suggestedRetryTime = -1;
    {
        std::lock_guard<std::mutex> lock(mLock);
        int slot = -1;
        for (int i = 0; i < kMaxCalls && slot < 0; i++)
            if (mCalls[i].active && mApn[i] == p.apn) slot = i;
        if (slot >= 0) {
            result = makeResult(mCalls[slot]);
        } else {
            for (int i = 0; i < kMaxCalls && slot < 0; i++)
                if (!mCalls[i].active) slot = i;
            if (slot >= 0) {
                data_request req = {};
                req.apn = p.apn.c_str();
                req.user = p.user.c_str();
                req.password = p.password.c_str();
                req.auth = p.authType == data::ApnAuthType::PAP_NO_CHAP ? 1
                           : p.authType == data::ApnAuthType::NO_PAP_CHAP ? 2
                           : p.authType == data::ApnAuthType::PAP_CHAP && !p.user.empty() ? 3
                                                                                      : 0;
                req.ipv4 = p.protocol != data::PdpProtocolType::IPV6;
                req.ipv6 = p.protocol != data::PdpProtocolType::IP;
                int reason = 0;
                int rc = data_call_start(&mCalls[slot], &req, &reason);
                ALOGI("setup '%s' on wwan%d: %d (end reason %d)", req.apn, slot, rc, reason);
                if (!rc) {
                    mApn[slot] = p.apn;
                    result = makeResult(mCalls[slot]);
                }
            }
        }
    }
    if (mResp) mResp->setupDataCallResponse(rspInfo(in_serial), result);
    return ::ndk::ScopedAStatus::ok();
}

::ndk::ScopedAStatus RadioData::deactivateDataCall(int32_t in_serial, int32_t in_cid,
                                                   data::DataRequestReason) {
    std::vector<data::SetupDataCallResult> list;
    {
        std::lock_guard<std::mutex> lock(mLock);
        if (in_cid >= 0 && in_cid < kMaxCalls && mCalls[in_cid].active)
            data_call_stop(&mCalls[in_cid]);
        list = callList();
    }
    if (mResp) mResp->deactivateDataCallResponse(rspInfo(in_serial));
    if (mInd) mInd->dataCallListChanged(RadioIndicationType::UNSOLICITED, list);
    return ::ndk::ScopedAStatus::ok();
}

::ndk::ScopedAStatus RadioData::getDataCallList(int32_t in_serial) {
    std::vector<data::SetupDataCallResult> list;
    {
        std::lock_guard<std::mutex> lock(mLock);
        list = callList();
    }
    if (mResp) mResp->getDataCallListResponse(rspInfo(in_serial), list);
    return ::ndk::ScopedAStatus::ok();
}

::ndk::ScopedAStatus RadioData::setDataAllowed(int32_t in_serial, bool) {
    if (mResp) mResp->setDataAllowedResponse(rspInfo(in_serial));
    return ::ndk::ScopedAStatus::ok();
}

::ndk::ScopedAStatus RadioData::setDataProfile(int32_t in_serial,
                                               const std::vector<data::DataProfileInfo>&) {
    if (mResp) mResp->setDataProfileResponse(rspInfo(in_serial));
    return ::ndk::ScopedAStatus::ok();
}

::ndk::ScopedAStatus RadioData::setInitialAttachApn(int32_t in_serial,
                                                    const std::optional<data::DataProfileInfo>&) {
    if (mResp) mResp->setInitialAttachApnResponse(rspInfo(in_serial));
    return ::ndk::ScopedAStatus::ok();
}
