/*
 * Version of the CA Gateway: three numbers (semantic versioning) and a suffix, "~a1" for the
 * first alpha version, "" for a release, "...-DEV" between releases. ('~' sorts before the
 * release itself in package versions; git tags, where it isn't allowed, have '-' instead.)
 * documentation/conf.py reads the version from here.
 */
#ifndef INC_gateVersion_H
#define INC_gateVersion_H

#define GATEWAY_VERSION      3
#define GATEWAY_REVISION     0
#define GATEWAY_MODIFICATION 0
#define GATEWAY_SUFFIX       "~a2-DEV"

#define GATEWAY_STRINGIFY_(x) #x
#define GATEWAY_STRINGIFY(x) GATEWAY_STRINGIFY_(x)
#define GATEWAY_VERSION_STRING \
    GATEWAY_STRINGIFY(GATEWAY_VERSION) "." GATEWAY_STRINGIFY(GATEWAY_REVISION) "." \
    GATEWAY_STRINGIFY(GATEWAY_MODIFICATION) GATEWAY_SUFFIX

#endif /* INC_gateVersion_H */
