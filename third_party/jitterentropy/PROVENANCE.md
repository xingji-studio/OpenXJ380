# CPU Jitter RNG

Upstream [jitterentropy-library v3.7.0](https://github.com/smuellerDD/jitterentropy-library/tree/e783cf1c450bce4d72f95c9f9c84546a6094976a),
commit `e783cf1c450bce4d72f95c9f9c84546a6094976a`. The public header, internal
header, and base, gcd, health, noise, sha3 and timer sources and headers
are unmodified. These files carry the BSD option or refer to the upstream
LICENSE. Both builds select the three-clause BSD terms. Preserve the notices
for Stephan Mueller and Joshua E. Hill with binaries.

The kernel supplies its own platform header in kernel/jent. No upstream
user-space port, status reporting, thread timer, system library or external
cryptography backend is linked. Compile the entire collector with -O0.
