# jwt-cpp (vendored)

Vendored copy of [Thalhammer/jwt-cpp](https://github.com/Thalhammer/jwt-cpp) v0.7.0
(header-only, MIT — see `LICENSE`). It is used by `filters/MagmaSubscriberJwtAuthFilter`
and `utils/JwtUtils` to issue and verify HS256 JWTs for subscriber accounts.

The include root is `external_deps/jwt-cpp/include`, added to the target's include
directories in the top-level `CMakeLists.txt`. Refresh by copying the `include/`
directory and `LICENSE` from a newer upstream tag.
