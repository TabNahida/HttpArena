#include "endpoints.hpp"

#include <libdeflate.h>
#include "yyjson.h"

#include <cstdlib>
#include <memory>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace arena {
namespace {
using Document = std::unique_ptr<yyjson_doc, decltype(&yyjson_doc_free)>;
using Output = std::unique_ptr<yyjson_mut_doc, decltype(&yyjson_mut_doc_free)>;

template<class T>
T checked(T result) {
    if (!result) throw std::bad_alloc();
    return result;
}

std::string serialize(yyjson_mut_doc* doc) {
    std::size_t size;
    std::unique_ptr<char, decltype(&std::free)> bytes(
        checked(yyjson_mut_write(doc, 0, &size)), std::free);
    return {bytes.get(), size};
}

// Borrow keys and strings until serialization finishes. Only POST requests
// supply a rotation. GET uses the same visitor to copy the dataset in order.
yyjson_mut_val* transform(yyjson_mut_doc* doc, yyjson_val* value, std::optional<unsigned> rotation, unsigned depth) {
    if (depth > 64) throw std::length_error("JSON nesting");
    std::size_t i, n;
    yyjson_val* item;
    if (yyjson_is_arr(value)) {
        auto* result = checked(yyjson_mut_arr(doc));
        yyjson_arr_foreach(value, i, n, item) {
            auto* element = transform(doc, item, rotation, depth + 1);
            if (rotation) checked(yyjson_mut_arr_prepend(result, element));
            else checked(yyjson_mut_arr_append(result, element));
        }
        // Prepending reverses the array. yyjson rotates left by the given index.
        if (rotation && n > 1 && *rotation % n)
            checked(yyjson_mut_arr_rotate(result, n - *rotation % n));
        return result;
    }
    if (yyjson_is_obj(value)) {
        auto* result = checked(yyjson_mut_obj(doc));
        yyjson_val* key;
        yyjson_obj_foreach(value, i, n, key, item) {
            auto* name = checked(yyjson_mut_strn(doc, yyjson_get_str(key), yyjson_get_len(key)));
            checked(yyjson_mut_obj_add(result, name, transform(doc, item, rotation, depth + 1)));
        }
        return result;
    }
    if (yyjson_is_str(value))
        return checked(yyjson_mut_strn(doc, yyjson_get_str(value), yyjson_get_len(value)));
    return checked(yyjson_val_mut_copy(doc, value));
}

http::response round_trip(const http::request& request) {
    auto k = parameter(request.target, "k");
    if (!k || *k < 0 || *k > 999'999'999) return http::text("Invalid rotation", 400);
    Document input(yyjson_read(request.body.data(), request.body.size(), 0), yyjson_doc_free);
    auto* root = yyjson_doc_get_root(input.get());
    if (!root || (!yyjson_is_obj(root) && !yyjson_is_arr(root))) return http::text("Invalid JSON", 400);
    Output out(checked(yyjson_mut_doc_new(nullptr)), yyjson_mut_doc_free);
    yyjson_mut_doc_set_val_pool_size(out.get(), yyjson_doc_get_val_count(input.get()));
    try {
        yyjson_mut_doc_set_root(out.get(), transform(out.get(), root, *k, 0));
    } catch (const std::length_error&) {
        return http::text("JSON nesting limit exceeded", 400);
    }
    return http::json(serialize(out.get()));
}

std::string gzip(std::string_view json) {
    static thread_local std::unique_ptr<libdeflate_compressor, decltype(&libdeflate_free_compressor)> codec(
        checked(libdeflate_alloc_compressor(1)), libdeflate_free_compressor);
    std::string body(libdeflate_gzip_compress_bound(codec.get(), json.size()), '\0');
    auto n = libdeflate_gzip_compress(codec.get(), json.data(), json.size(), body.data(), body.size());
    if (!n) throw std::runtime_error("gzip failed");
    body.resize(n);
    return body;
}

class Dataset {
    Document data{yyjson_read_file("/data/dataset.json", 0, nullptr, nullptr), yyjson_doc_free};
    struct Row {
        yyjson_val* value;
        std::uint64_t price, quantity;
    };
    std::vector<Row> rows;

public:
    Dataset() {
        auto* root = yyjson_doc_get_root(data.get());
        if (!yyjson_is_arr(root)) throw std::runtime_error("Cannot read /data/dataset.json");
        std::size_t i, n;
        yyjson_val* row;
        yyjson_arr_foreach(root, i, n, row) {
            auto* price = yyjson_obj_get(row, "price");
            auto* quantity = yyjson_obj_get(row, "quantity");
            if (!yyjson_is_uint(price) || !yyjson_is_uint(quantity))
                throw std::runtime_error("Invalid price or quantity");
            rows.push_back({row, yyjson_get_uint(price), yyjson_get_uint(quantity)});
        }
    }

    http::response items(const http::request& request) const {
        auto count = integer(request.path_param("count"));
        auto m = parameter(request.target, "m");
        if (!count || *count < 0 || static_cast<std::size_t>(*count) > rows.size() || !m || *m < 0)
            return http::text("Invalid count or multiplier", 400);

        Output out(checked(yyjson_mut_doc_new(nullptr)), yyjson_mut_doc_free);
        auto* doc = out.get();
        // Reserve an estimate. yyjson grows the pool for larger records.
        yyjson_mut_doc_set_val_pool_size(doc, 5 + 26 * static_cast<std::size_t>(*count));
        auto* root = checked(yyjson_mut_obj(doc));
        auto* items = checked(yyjson_mut_obj_add_arr(doc, root, "items"));
        for (int i = 0; i < *count; ++i) {
            const auto& [row, price, quantity] = rows[i];
            std::uint64_t total;
            if (__builtin_mul_overflow(price, quantity, &total) ||
                __builtin_mul_overflow(total, static_cast<unsigned>(*m), &total))
                return http::text("Total out of range", 400);
            auto* copy = transform(doc, row, std::nullopt, 0);
            checked(yyjson_mut_obj_add_uint(doc, copy, "total", total));
            checked(yyjson_mut_arr_append(items, copy));
        }
        checked(yyjson_mut_obj_add_uint(doc, root, "count", *count));
        yyjson_mut_doc_set_root(doc, root);
        auto response = http::json(serialize(doc));
        response.headers.push_back({"vary", "Accept-Encoding"});
        if (quality(request.headers.get("accept-encoding"), "gzip") > 0) {
            response.body = gzip(response.body);
            response.headers.push_back({"content-encoding", "gzip"});
        }
        return response;
    }
};
} // namespace

void add_json_routes(http::router& app) {
    app.post("/json", round_trip);
    static const Dataset data;
    app.get("/json/:count", [](const http::request& request) {
        return data.items(request);
    });
}
} // namespace arena
