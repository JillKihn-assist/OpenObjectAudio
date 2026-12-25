# SPDX-License-Identifier: Apache-2.0
# ABI cross-tests link their old hosts to the exact SDK shipped with the snapshot.
if(NOT DEFINED OOA_TEST_SDK_VERSION)
    file(STRINGS "${CMAKE_CURRENT_LIST_DIR}/../VERSION" OOA_TEST_SDK_VERSION)
endif()
