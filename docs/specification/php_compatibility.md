# SantientPHP Language Identity & PHP Compatibility Matrix

**Design Decision:** SantientPHP (`sphc`) is an **independent, PHP-syntax-inspired systems and application programming language** with a curated PHP-compatible subset—not a drop-in replacement for Zend PHP 8.x.

> [!IMPORTANT]
> **Explicit Non-Goals:** SantientPHP does **not** claim compatibility with Laravel, Symfony, WordPress, Composer (`composer.json` / PSR-4 autoloaders), or arbitrary third-party PHP extensions.

---

## 1. Supported PHP-Compatible Subset (`--mode=dynamic` / `--compat-php`)

| Feature | Status | Implementation Notes |
| :--- | :--- | :--- |
| **`<?php` Opening Tag & Basic Syntax** | **Supported** | Required at start of `.sph` files; closing `?>` omitted. |
| **Dynamic `$var` Bindings** | **Supported** | Backed by heap-allocated `sph_value` tagged union (`null`, `bool`, `i64`, `f64`, `string`, `array`, `object`) with integer-boundary and overflow checks (v0.3.2). |
| **Loose Arithmetic & Comparisons** | **Supported** | `sph_dynamic_add/sub/mul/div/mod/concat` and `sph_dynamic_eq/ne/lt/le/gt/ge`. |
| **Associative & Indexed Arrays** | **Supported** | `sph_array` (`$arr = ["a" => 1]`, `$arr[] = 2`, `foreach ($arr as $k => $v)`). |
| **Core PHP Helpers** | **Supported** | `echo`, `var_dump`, `strlen`, `substr`, `strpos`, `explode`, `implode`, `array_push`, `array_pop`, `array_keys`, `array_values`, `in_array`, `array_key_exists`, `intval`, `sprintf`. |
| **Classes, Interfaces, Methods** | **Supported (Curated)** | Single inheritance/interface dispatch, `new`, `$this`, `__construct`, `__destruct`. |
| **Exceptions (`try`/`catch`/`throw`)** | **Supported (TLS/Fiber-Safe)** | Thread-local & fiber-local `sph_setjmp`/`sph_longjmp` unwinding with lexical scope cleanup. |
| **SQLite PDO & HTTP Client** | **Supported (Curated)** | Dynamically loaded `winsqlite3.dll`/`libsqlite3.so.0` and WinHTTP/cURL subset. |

---

## 2. Unsupported PHP Features (By Design or Outside Current Scope)

- **Namespaces & Autoloading:** `namespace Foo\Bar;`, `use`, PSR-4 / Composer `vendor/`.
- **Traits, Anonymous Classes, Generators:** `trait`, `yield`, `Fiber` (PHP 8.1 class; SPH uses native `async fn`/`await`).
- **Magic Methods & Dynamic Eval:** `__get`, `__set`, `__call`, `eval()`, variable-variables (`$$x`).
- **MySQL / PostgreSQL PDO Drivers:** Only SQLite3 PDO is bundled.
- **PHP Extensions (`ext-*`):** Zend C API extensions are incompatible with SantientPHP's native ABI.
