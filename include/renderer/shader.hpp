#pragma once

#include <glad/glad.h>

#include <string>
#include <unordered_map>

namespace rtc {

// RAII wrapper around a linked GL program.
// Lifetime rule: every method that touches GL, including the destructor, requires the
// owning thread's OpenGL context to be current (see Architecture §3).
class Shader {
public:
    Shader() = default;
    Shader(const Shader&) = delete;
    Shader& operator=(const Shader&) = delete;
    Shader(Shader&& other) noexcept;
    Shader& operator=(Shader&& other) noexcept;
    ~Shader();

    bool load_from_files(const std::string& vertex_path,
                         const std::string& fragment_path,
                         std::string* error);

    void destroy() noexcept;
    bool valid() const noexcept { return program_ != 0; }
    GLuint program() const noexcept { return program_; }

    void use() const noexcept;

    // Uniform setters; silently no-op when the uniform is absent/unused.
    void set_int(const char* name, int value) const;
    void set_vec2(const char* name, float x, float y) const;
    void set_vec3(const char* name, float x, float y, float z) const;
    void set_mat3(const char* name, const float* values9) const;

private:
    GLint uniform_location(const char* name) const;

    GLuint program_ = 0;
    mutable std::unordered_map<std::string, GLint> uniform_cache_;
};

}  // namespace rtc
