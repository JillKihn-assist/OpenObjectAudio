// SPDX-License-Identifier: Apache-2.0
#pragma once

/* One polar object in APR_1001. TP_0002 selects PCM track 2 of two
   interleaved float tracks. Each frame lasts four samples at 48 kHz. */
#define SADM_FLOW "d6fd5eaf-e6b5-41ce-bbd0-567d514ab57e"
#define SADM_DURATION "00:00:00.00004S48000"
#define SADM_FRAME(id, start, type) \
    "<frame version='ITU-R_BS.2125-1'><frameHeader><frameFormat frameFormatID='FF_0000000" id \
    "' start='16:00:00." start "S48000' duration='" SADM_DURATION "' type='" type "' flowID='" SADM_FLOW "' "
#define SADM_TRANSPORT(id, track) \
    "<transportTrackFormat transportID='" id "'><audioTrack trackID='" track "'>" \
    "<audioTrackUIDRef>ATU_00000001</audioTrackUIDRef></audioTrack></transportTrackFormat>"
#define SADM_TRANSPORTS SADM_TRANSPORT("TP_0001", "1") SADM_TRANSPORT("TP_0002", "2")
#define SADM_METADATA "</frameHeader><audioFormatExtended version='ITU-R_BS.2076-2'>"
#define SADM_END_FRAME "</audioFormatExtended></frame>"
#define SADM_PROGRAMME(name) \
    "<audioProgramme audioProgrammeID='APR_1001' audioProgrammeName='" name "' start='16:00:00.00000'>" \
    "<audioContentIDRef>ACO_1001</audioContentIDRef></audioProgramme>"
#define SADM_STATIC_ELEMENTS \
    SADM_PROGRAMME("first") \
    "<audioContent audioContentID='ACO_1001' audioContentName='c'>" \
    "<audioObjectIDRef>AO_1001</audioObjectIDRef></audioContent>" \
    "<audioObject audioObjectID='AO_1001' audioObjectName='o'>" \
    "<audioPackFormatIDRef>AP_00031001</audioPackFormatIDRef>" \
    "<audioTrackUIDRef>ATU_00000001</audioTrackUIDRef></audioObject>" \
    "<audioPackFormat audioPackFormatID='AP_00031001' audioPackFormatName='p' " \
    "typeLabel='0003' typeDefinition='Objects'>" \
    "<audioChannelFormatIDRef>AC_00031001</audioChannelFormatIDRef></audioPackFormat>" \
    "<audioTrackUID UID='ATU_00000001'><audioChannelFormatIDRef>AC_00031001</audioChannelFormatIDRef>" \
    "<audioPackFormatIDRef>AP_00031001</audioPackFormatIDRef></audioTrackUID>"
#define SADM_CHANNEL(id, angle) \
    "<audioChannelFormat audioChannelFormatID='AC_00031001' audioChannelFormatName='c' " \
    "typeLabel='0003' typeDefinition='Objects'><audioBlockFormat audioBlockFormatID='AB_00031001_0000000" id \
    "' lstart='00:00:00.00000' lduration='" SADM_DURATION "'><position coordinate='azimuth'>" angle "</position>" \
    "<position coordinate='elevation'>0</position></audioBlockFormat></audioChannelFormat>"

static const char adm_serial_full[] =
    SADM_FRAME("1", "00000", "full") "timeReference='local'/>"
    SADM_TRANSPORTS SADM_METADATA SADM_STATIC_ELEMENTS SADM_CHANNEL("1", "30") SADM_END_FRAME;
