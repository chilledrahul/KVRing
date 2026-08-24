# Testing

The project is structured so the KV engine, hash ring, protocol, WAL, and network
layers can be unit/integration tested independently.

Recommended next addition is GoogleTest or Catch2. For a dependency-free smoke
test, run three nodes and exercise SET/GET/DELETE/EXISTS through the router.
