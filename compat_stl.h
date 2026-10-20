#ifndef ZHAPP_COMPAT_STL_H
#define ZHAPP_COMPAT_STL_H

/*
 * The WDK 7.1 user-mode build does not put the VC9 STL headers on the normal
 * include path.  zhapp only needs a tiny subset of string/vector behavior, so
 * keep this local replacement instead of making the legacy build depend on a
 * separate C++ library installation.
 */

#include <stddef.h>
#include <string.h>
#include <wchar.h>
#include <windows.h>

inline void *operator new(size_t, void *place) { return place; }
inline void operator delete(void *, void *) {}

namespace std
{
class string
{
public:
    static const size_t npos = (size_t)-1;

    string() : data_(0), size_(0), capacity_(0) {}
    string(const char *text) : data_(0), size_(0), capacity_(0)
    {
        if (text) assign(text, strlen(text));
    }
    string(const string &other) : data_(0), size_(0), capacity_(0)
    {
        assign(other.data_, other.size_);
    }
    ~string() { if (data_) HeapFree(GetProcessHeap(), 0, data_); }

    string &operator=(const string &other)
    {
        if (this != &other) assign(other.data_, other.size_);
        return *this;
    }
    string &operator=(const char *text)
    {
        if (text) assign(text, strlen(text)); else clear();
        return *this;
    }

    void clear() { size_ = 0; terminate(); }
    bool empty() const { return size_ == 0; }
    size_t size() const { return size_; }
    const char *data() const { return data_ ? data_ : ""; }
    const char *c_str() const { return data(); }
    char &operator[](size_t index) { return data_[index]; }
    const char &operator[](size_t index) const { return data_[index]; }

    void reserve(size_t capacity) { ensure(capacity); }

    void assign(const char *text, size_t length)
    {
        if (!text && length) return;
        ensure(length);
        if (length) CopyMemory(data_, text, length);
        size_ = length;
        terminate();
    }
    void assign(size_t count, char value)
    {
        ensure(count);
        if (count) memset(data_, value, count);
        size_ = count;
        terminate();
    }

    void append(const char *text)
    {
        if (text) append(text, strlen(text));
    }
    void append(const char *text, size_t length)
    {
        size_t old = size_;
        ensure(old + length);
        if (length) CopyMemory(data_ + old, text, length);
        size_ = old + length;
        terminate();
    }
    void append(const string &other) { append(other.data_, other.size_); }
    void push_back(char value)
    {
        ensure(size_ + 1);
        data_[size_++] = value;
        terminate();
    }

    size_t find(char value) const
    {
        size_t i;
        for (i = 0; i < size_; ++i)
            if (data_[i] == value) return i;
        return npos;
    }

    bool operator==(const char *text) const
    {
        return text && strcmp(c_str(), text) == 0;
    }
    bool operator!=(const char *text) const { return !(*this == text); }

private:
    char *data_;
    size_t size_;
    size_t capacity_;

    void ensure(size_t needed)
    {
        size_t next;
        char *replacement;
        if (needed <= capacity_) return;
        next = capacity_ ? capacity_ : 64;
        while (next < needed)
            next = next > ((size_t)-1) / 2 ? needed : next * 2;
        replacement = (char *)HeapAlloc(GetProcessHeap(), 0, next + 1);
        if (!replacement) return;
        if (data_ && size_) CopyMemory(replacement, data_, size_);
        if (data_) HeapFree(GetProcessHeap(), 0, data_);
        data_ = replacement;
        capacity_ = next;
        terminate();
    }
    void terminate()
    {
        if (data_) data_[size_] = 0;
    }
};

class wstring
{
public:
    static const size_t npos = (size_t)-1;

    wstring() : data_(0), size_(0), capacity_(0) {}
    wstring(const wchar_t *text) : data_(0), size_(0), capacity_(0)
    {
        if (text) assign(text, wcslen(text));
    }
    wstring(const wstring &other) : data_(0), size_(0), capacity_(0)
    {
        assign(other.data_, other.size_);
    }
    ~wstring() { if (data_) HeapFree(GetProcessHeap(), 0, data_); }

    wstring &operator=(const wstring &other)
    {
        if (this != &other) assign(other.data_, other.size_);
        return *this;
    }

    bool empty() const { return size_ == 0; }
    size_t size() const { return size_; }
    const wchar_t *c_str() const { return data_ ? data_ : L""; }
    wchar_t &operator[](size_t index) { return data_[index]; }
    const wchar_t &operator[](size_t index) const { return data_[index]; }
    wchar_t &at(size_t index) { return data_[index]; }
    const wchar_t &at(size_t index) const { return data_[index]; }

    void assign(const wchar_t *text, size_t length)
    {
        ensure(length);
        if (length) CopyMemory(data_, text, length * sizeof(wchar_t));
        size_ = length;
        terminate();
    }
    void assign(size_t count, wchar_t value)
    {
        size_t i;
        ensure(count);
        for (i = 0; i < count; ++i) data_[i] = value;
        size_ = count;
        terminate();
    }
    void push_back(wchar_t value)
    {
        ensure(size_ + 1);
        data_[size_++] = value;
        terminate();
    }
    void append(const wchar_t *text)
    {
        size_t length = text ? wcslen(text) : 0;
        size_t old = size_;
        ensure(old + length);
        if (length) CopyMemory(data_ + old, text, length * sizeof(wchar_t));
        size_ = old + length;
        terminate();
    }
    void erase(size_t index)
    {
        if (index > size_) return;
        size_ = index;
        terminate();
    }
    size_t find_last_of(const wchar_t *set) const
    {
        size_t i;
        if (!set) return npos;
        for (i = size_; i > 0; --i)
            if (wcschr(set, data_[i - 1])) return i - 1;
        return npos;
    }
    wstring substr(size_t start) const
    {
        wstring result;
        if (start < size_) result.assign(data_ + start, size_ - start);
        return result;
    }
    bool operator==(const wstring &other) const
    {
        return size_ == other.size_ &&
               (!size_ || wmemcmp(data_, other.data_, size_) == 0);
    }
    bool operator!=(const wstring &other) const { return !(*this == other); }

private:
    wchar_t *data_;
    size_t size_;
    size_t capacity_;

    void ensure(size_t needed)
    {
        size_t next;
        wchar_t *replacement;
        if (needed <= capacity_) return;
        next = capacity_ ? capacity_ : 64;
        while (next < needed)
            next = next > ((size_t)-1) / 2 ? needed : next * 2;
        replacement = (wchar_t *)HeapAlloc(GetProcessHeap(), 0,
                                            (next + 1) * sizeof(wchar_t));
        if (!replacement) return;
        if (data_ && size_)
            CopyMemory(replacement, data_, size_ * sizeof(wchar_t));
        if (data_) HeapFree(GetProcessHeap(), 0, data_);
        data_ = replacement;
        capacity_ = next;
        terminate();
    }
    void terminate()
    {
        if (data_) data_[size_] = 0;
    }
};

template<class T>
class vector
{
public:
    vector() : data_(0), size_(0), capacity_(0) {}
    ~vector()
    {
        clear();
        if (data_) HeapFree(GetProcessHeap(), 0, data_);
    }
    bool empty() const { return size_ == 0; }
    size_t size() const { return size_; }
    void push_back(const T &value)
    {
        ensure(size_ + 1);
        if (size_ < capacity_)
        {
            new (data_ + size_) T(value);
            ++size_;
        }
    }
    T &back() { return data_[size_ - 1]; }
    T &operator[](size_t index) { return data_[index]; }
    const T &operator[](size_t index) const { return data_[index]; }
    void pop_back()
    {
        if (size_) { data_[size_ - 1].~T(); --size_; }
    }
    void clear()
    {
        while (size_) pop_back();
    }

private:
    T *data_;
    size_t size_;
    size_t capacity_;

    void ensure(size_t needed)
    {
        size_t next;
        T *replacement;
        size_t i;
        if (needed <= capacity_) return;
        next = capacity_ ? capacity_ : 16;
        while (next < needed)
            next = next > ((size_t)-1) / 2 ? needed : next * 2;
        replacement = (T *)HeapAlloc(GetProcessHeap(), 0, next * sizeof(T));
        if (!replacement) return;
        for (i = 0; i < size_; ++i)
        {
            new (replacement + i) T(data_[i]);
            data_[i].~T();
        }
        if (data_) HeapFree(GetProcessHeap(), 0, data_);
        data_ = replacement;
        capacity_ = next;
    }
};
}

#endif
