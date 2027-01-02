// A long run of bytes kept in pieces. Joining a build history or a display mesh into one block for
// a save, only to write it to a file, costs the same memory once more, and twice while it grows.
#pragma once

#include <algorithm>
#include <cstddef>
#include <cstring>
#include <memory>
#include <streambuf>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace chudware::util {

// Pieces in order. They point at bytes that somebody else keeps.
struct PieceList {
    std::vector<std::string_view> pieces;
    std::size_t size = 0;

    void append(std::string_view bytes) {
        if (bytes.empty()) return;
        size += bytes.size();
        if (!pieces.empty() && pieces.back().data() + pieces.back().size() == bytes.data())
            pieces.back() = {pieces.back().data(), pieces.back().size() + bytes.size()};
        else
            pieces.push_back(bytes);
    }
    void append(const PieceList& more) {
        for (const std::string_view piece : more.pieces) append(piece);
    }
};

// A run and its bytes. The same kept bytes may occur in it many times.
class BytePieces {
public:
    BytePieces() = default;
    BytePieces(BytePieces&&) = default;
    BytePieces& operator=(BytePieces&&) = default;

    // All of `bytes`, which `owner` keeps alive.
    static BytePieces lent(std::string_view bytes, std::shared_ptr<const void> owner) {
        BytePieces run;
        run.run_.append(bytes);
        run.owner_ = std::move(owner);
        return run;
    }
    static BytePieces of(std::string bytes) {
        const auto owner = std::make_shared<const std::string>(std::move(bytes));
        return lent(*owner, owner);
    }

    // A copy that lasts as long as this run, but is not in it yet.
    std::string_view keep(std::string_view bytes) {
        if (bytes.size() > room_) {
            room_ = std::max(bytes.size(), std::min(kBlock, std::max(kept_, kFirstBlock)));
            blocks_.emplace_back(new char[room_]);
            next_ = blocks_.back().get();
        }
        std::memcpy(next_, bytes.data(), bytes.size());
        const std::string_view copy(next_, bytes.size());
        next_ += bytes.size();
        room_ -= bytes.size();
        kept_ += bytes.size();
        return copy;
    }
    // Bytes from keep(), one piece or several.
    template<class Kept>
    void append(const Kept& kept) { run_.append(kept); }

    std::size_t size() const { return run_.size; }
    bool empty() const { return run_.size == 0; }
    const std::vector<std::string_view>& pieces() const { return run_.pieces; }
    std::string str() const {
        std::string out;
        out.reserve(run_.size);
        for (const std::string_view piece : run_.pieces) out += piece;
        return out;
    }

private:
    static constexpr std::size_t kFirstBlock = 4096, kBlock = 1u << 20;
    PieceList run_;
    std::shared_ptr<const void> owner_;
    std::vector<std::unique_ptr<char[]>> blocks_;
    char* next_ = nullptr;
    std::size_t room_ = 0, kept_ = 0;
};

// A stream buffer that writes into `store` and lists the pieces in `to`, the last of them once it
// is flushed.
class PieceWriter final : public std::streambuf {
public:
    PieceWriter(BytePieces& store, PieceList& to) : store_(store), to_(to) { restart(); }

private:
    void restart() { setp(buffer_, buffer_ + sizeof(buffer_)); }
    int sync() override {
        to_.append(store_.keep({pbase(), static_cast<std::size_t>(pptr() - pbase())}));
        restart();
        return 0;
    }
    int_type overflow(int_type c) override {
        sync();
        return traits_type::eq_int_type(c, traits_type::eof())
                   ? traits_type::not_eof(c) : sputc(traits_type::to_char_type(c));
    }
    // The kernel's writers ask where they are. They never move.
    pos_type seekoff(off_type off, std::ios_base::seekdir from, std::ios_base::openmode) override {
        if (off != 0 || from != std::ios_base::cur) return pos_type(off_type(-1));
        return pos_type(static_cast<off_type>(to_.size) + (pptr() - pbase()));
    }

    BytePieces& store_;
    PieceList& to_;
    char buffer_[8192];
};

// Reads bytes where they are. A string stream would copy them.
class ReadInPlace final : public std::streambuf {
public:
    explicit ReadInPlace(std::string_view bytes) {
        char* data = const_cast<char*>(bytes.data());  // a get area is never written
        setg(data, data, data + bytes.size());
    }

private:
    pos_type seekoff(off_type off, std::ios_base::seekdir from, std::ios_base::openmode) override {
        const off_type base = from == std::ios_base::beg   ? 0
                              : from == std::ios_base::cur ? gptr() - eback()
                                                           : egptr() - eback();
        if (base + off < 0 || base + off > egptr() - eback()) return pos_type(off_type(-1));
        setg(eback(), eback() + base + off, egptr());
        return pos_type(base + off);
    }
    pos_type seekpos(pos_type at, std::ios_base::openmode which) override {
        return seekoff(off_type(at), std::ios_base::beg, which);
    }
};

}  // namespace chudware::util
