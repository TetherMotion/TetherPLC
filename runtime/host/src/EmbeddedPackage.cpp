/* EmbeddedPackage.cpp — weak binding to the monolith package blob.
 * SPDX-License-Identifier: Apache-2.0 OR MPL-2.0 */

#include <tplc/host/EmbeddedPackage.hpp>

extern "C" {
extern const uint8_t tplc_embedded_pkg_start[] __attribute__((weak));
extern const uint8_t tplc_embedded_pkg_end[] __attribute__((weak));
}

namespace tplc {

EmbeddedPackageSpan embeddedPackageSpan() {
    if (&tplc_embedded_pkg_start == nullptr ||
        &tplc_embedded_pkg_end == nullptr)
        return {};
    const uint8_t* begin = tplc_embedded_pkg_start;
    const uint8_t* end = tplc_embedded_pkg_end;
    if (end < begin) return {};
    return {begin, size_t(end - begin)};
}

bool embeddedPackageAvailable() {
    return embeddedPackageSpan().size != 0;
}

} /* namespace tplc */
