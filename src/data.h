// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <mutex>
#include <thread>

#include "data_call.h"
#include "gen/data_base.h"

class RadioData : public RadioDataBase {
    static constexpr int kMaxCalls = 4;

    std::mutex mLock;
    data_call mCalls[kMaxCalls];
    std::string mApn[kMaxCalls];
    std::thread mMonitor;

    std::vector<::aidl::android::hardware::radio::data::SetupDataCallResult> callList();
    void monitor();

  protected:
    void onResponseFunctionsSet() override;

  public:
    RadioData();

    ::ndk::ScopedAStatus setupDataCall(
            int32_t in_serial, ::aidl::android::hardware::radio::AccessNetwork in_accessNetwork,
            const ::aidl::android::hardware::radio::data::DataProfileInfo& in_dataProfileInfo,
            bool in_roamingAllowed,
            ::aidl::android::hardware::radio::data::DataRequestReason in_reason,
            const std::vector<::aidl::android::hardware::radio::data::LinkAddress>& in_addresses,
            const std::vector<std::string>& in_dnses, int32_t in_pduSessionId,
            const std::optional<::aidl::android::hardware::radio::data::SliceInfo>& in_sliceInfo,
            bool in_matchAllRuleAllowed) override;
    ::ndk::ScopedAStatus deactivateDataCall(
            int32_t in_serial, int32_t in_cid,
            ::aidl::android::hardware::radio::data::DataRequestReason in_reason) override;
    ::ndk::ScopedAStatus getDataCallList(int32_t in_serial) override;
    ::ndk::ScopedAStatus setDataAllowed(int32_t in_serial, bool in_allow) override;
    ::ndk::ScopedAStatus setDataProfile(
            int32_t in_serial,
            const std::vector<::aidl::android::hardware::radio::data::DataProfileInfo>& in_profiles)
            override;
    ::ndk::ScopedAStatus setInitialAttachApn(
            int32_t in_serial,
            const std::optional<::aidl::android::hardware::radio::data::DataProfileInfo>&
                    in_dataProfileInfo) override;
};
