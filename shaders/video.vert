#version 330 core

layout(location = 0) in vec2 aPos;
layout(location = 1) in vec2 aTexCoord;

// Aspect-ratio correction (letterbox): 1,1 keeps the quad full-window.
uniform vec2 uScale;

out vec2 vTexCoord;

void main() {
    gl_Position = vec4(aPos * uScale, 0.0, 1.0);
    vTexCoord = aTexCoord;
}
