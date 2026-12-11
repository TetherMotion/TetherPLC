/* EmbeddedPackage.hpp — access to the package blob embedded in a
 * monolithic executable. The blob is the normal .tplc container; the
 * statically linked program is the execution path, while the package
 * supplies manifest/layout/symmap/deploy-map/migration metadata.
 * SPDX-License-Identifier: Apache-2.0 OR MPL-2.0 */
#ifndef TPLC_HOST_EMBEDDED_PACKAGE_HPP
#define TPLC_HOST_EMBEDDED_PACKAGE_HPP

#include <cstddef>
#include <cstdint>

namespace tplc {

struct EmbeddedPackageSpan {
    const uint8_t* data = nullptr;
    size_t size = 0;
};

EmbeddedPackageSpan embeddedPackageSpan();
bool embeddedPackageAvailable();

} /* namespace tplc */

#endif /* TPLC_HOST_EMBEDDED_PACKAGE_HPP */
