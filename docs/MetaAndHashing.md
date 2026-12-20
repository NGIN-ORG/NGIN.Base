# Meta and hashing

The Meta area supplies compile-time identity and callable inspection:

- `TypeId` hashes the compiler-derived qualified name
- `SymbolId` and `ReflectionIdentity` provide NGIN-facing identifiers
- `TypeName` exposes compiler-derived diagnostic names
- `FunctionTraits`, `TypeTraits`, and `EnumTraits` support constrained generic
  code

The Hashing area contains FNV hashing plus CRC/checksum facilities. Use FNV for
stable non-cryptographic identifiers and hash tables. Use CRC/checksums for
accidental-corruption detection. Neither is a cryptographic integrity primitive;
use the Crypto component when an attacker can choose input.

Neither `TypeName` nor its `TypeId` hash is a portable wire or storage identity.
Persist an explicit schema or symbol identifier. Clang with libc++ can report
an alias such as `std::string_view` without template arguments. Resolving its
template as `std::basic_string_view` corrects the diagnostic name and changes
the corresponding hash. Rebuild consumers that compare these identifiers.
