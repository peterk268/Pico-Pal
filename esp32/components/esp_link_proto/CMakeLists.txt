# Header-only component. Exposes the SINGLE shared protocol header that
# lives in the repo root (../../../esp_link_proto.h) so the ESP and RP2350
# sides can never drift out of sync.
idf_component_register(INCLUDE_DIRS "${CMAKE_CURRENT_LIST_DIR}/../../..")
