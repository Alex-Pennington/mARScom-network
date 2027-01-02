#!/bin/sh
set -eu
tests="test_ale_only test_core_api test_frame test_route_next test_sis_controller test_s5066 test_core test_badday test_qsl_any test_receipt_address test_receipt_back test_parts test_send_payload_mode test_rx_service_link test_channels_record test_services_s2 test_greybeard test_link test_bbs_worlds test_ops test_tuner test_gale_key test_sched test_bbs test_import test_cp_link test_no_service_names test_third_station test_refused_cancel"
cmake --build "$1" -j "${JOBS:-4}" --target appliance-core $tests
ctest --test-dir "$1" --output-on-failure -R "^(layer_dependencies|test_check_service_tables|test_check_test_service_tables|$(echo "$tests" | tr ' ' '|'))$"
