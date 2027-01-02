// Stands in for the Widevine CDM in test_cdm_host, which loads it as a shared library.

#include "content_decryption_module.h"

const char* GetCdmVersion() { return "1.2.3.4"; }
