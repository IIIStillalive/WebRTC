#include "renderer/shader.hpp"

#include <fstream>
#include <sstream>
#include <utility>
#include <vector>

namespace rtc {

namespace {

std::string read_text_file(const std::string& path, std::string* error) {
    std::ifstream stream(path, std::ios::binary);
    if (!stream.is_open()) {
        if (error != nullptr) {
            *error = "cannot open file: " + path;
        }
        return {};
    }
    std::ostringstream buffer;
    buffer << stream.rdbuf();
    return buffer.str();
}

GLuint compile_stage(GLenum stage, const std::string& source, std::string* error) {
    const GLuint shader = glCreateShader(stage);
    if (shader == 0) {
        if (error != nullptr) {
            *error = "glCreateShader failed";
        }
        return 0;
    }

    const char* text = source.c_str();
    glShaderSource(shader, 1, &text, nullptr);
    glCompileShader(shader);

    GLint compiled = GL_FALSE;
    glGetShaderiv(shader, GL_COMPILE_STATUS, &compiled);
    if (compiled != GL_TRUE) {
        GLint log_length = 0;
        glGetShaderiv(shader, GL_INFO_LOG_LENGTH, &log_length);
        std::vector<char> log(static_cast<std::size_t>(log_length > 0 ? log_length : 1));
        glGetShaderInfoLog(shader, log_length, nullptr, log.data());
        if (error != nullptr) {
            *error = std::string(stage == GL_VERTEX_SHADER ? "vertex shader: " : "fragment shader: ") +
                     log.data();
        }
        glDeleteShader(shader);
        return 0;
    }
    return shader;
}

}  // namespace

Shader::Shader(Shader&& other) noexcept
    : program_(std::exchange(other.program_, 0)),
      uniform_cache_(std::move(other.uniform_cache_)) {}

Shader& Shader::operator=(Shader&& other) noexcept {
    if (this != &other) {
        destroy();
        program_ = std::exchange(other.program_, 0);
        uniform_cache_ = std::move(other.uniform_cache_);
    }
    return *this;
}

Shader::~Shader() {
    destroy();
}

bool Shader::load_from_files(const std::string& vertex_path,
                             const std::string& fragment_path,
                             std::string* error) {
    destroy();

    const std::string vertex_source = read_text_file(vertex_path, error);
    if (vertex_source.empty()) {
        return false;
    }
    const std::string fragment_source = read_text_file(fragment_path, error);
    if (fragment_source.empty()) {
        return false;
    }

    const GLuint vertex = compile_stage(GL_VERTEX_SHADER, vertex_source, error);
    if (vertex == 0) {
        return false;
    }

    const GLuint fragment = compile_stage(GL_FRAGMENT_SHADER, fragment_source, error);
    if (fragment == 0) {
        glDeleteShader(vertex);
        return false;
    }

    const GLuint program = glCreateProgram();
    glAttachShader(program, vertex);
    glAttachShader(program, fragment);
    glLinkProgram(program);

    GLint linked = GL_FALSE;
    glGetProgramiv(program, GL_LINK_STATUS, &linked);
    if (linked != GL_TRUE) {
        GLint log_length = 0;
        glGetProgramiv(program, GL_INFO_LOG_LENGTH, &log_length);
        std::vector<char> log(static_cast<std::size_t>(log_length > 0 ? log_length : 1));
        glGetProgramInfoLog(program, log_length, nullptr, log.data());
        if (error != nullptr) {
            *error = std::string("program link: ") + log.data();
        }
        glDeleteProgram(program);
        glDeleteShader(vertex);
        glDeleteShader(fragment);
        return false;
    }

    glDetachShader(program, vertex);
    glDetachShader(program, fragment);
    glDeleteShader(vertex);
    glDeleteShader(fragment);

    program_ = program;
    return true;
}

void Shader::destroy() noexcept {
    if (program_ != 0) {
        glDeleteProgram(program_);
        program_ = 0;
    }
    uniform_cache_.clear();
}

void Shader::use() const noexcept {
    if (program_ != 0) {
        glUseProgram(program_);
    }
}

GLint Shader::uniform_location(const char* name) const {
    if (program_ == 0) {
        return -1;
    }
    const auto it = uniform_cache_.find(name);
    if (it != uniform_cache_.end()) {
        return it->second;
    }
    const GLint location = glGetUniformLocation(program_, name);
    uniform_cache_.emplace(name, location);
    return location;
}

void Shader::set_int(const char* name, int value) const {
    const GLint location = uniform_location(name);
    if (location >= 0) {
        glUniform1i(location, value);
    }
}

void Shader::set_vec2(const char* name, float x, float y) const {
    const GLint location = uniform_location(name);
    if (location >= 0) {
        glUniform2f(location, x, y);
    }
}

void Shader::set_vec3(const char* name, float x, float y, float z) const {
    const GLint location = uniform_location(name);
    if (location >= 0) {
        glUniform3f(location, x, y, z);
    }
}

void Shader::set_mat3(const char* name, const float* values9) const {
    const GLint location = uniform_location(name);
    if (location >= 0) {
        // transpose = GL_TRUE: values9 is row-major, so GLSL receives M as written.
        glUniformMatrix3fv(location, 1, GL_TRUE, values9);
    }
}

}  // namespace rtc
