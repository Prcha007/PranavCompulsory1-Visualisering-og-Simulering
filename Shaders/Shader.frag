#version 450

layout(location = 0) in vec3 fragColor;
layout(location = 1) in vec3 fragPosition;
layout(location = 2) in vec3 fragNormal;

layout(location = 0) out vec4 outColor;

void main()
{
    //these positions match the fixed camera used in Renderer.cpp.
    const vec3 lightPosition = vec3(8.0, 16.0, 12.0);
    const vec3 cameraPosition = vec3(0.0, 14.0, 24.0);

    vec3 normal = fragNormal;

    //protect against geometry that does not yet have calculated normals.
    if (length(normal) < 0.0001)
    {
        normal = vec3(0.0, 1.0, 0.0);
    }
    else
    {
        normal = normalize(normal);
    }

    const vec3 lightColor = vec3(1.0, 0.95, 0.85);

    vec3 lightDirection =
        normalize(lightPosition - fragPosition);

    vec3 viewDirection =
        normalize(cameraPosition - fragPosition);

    //ambient component
    const float ambientStrength = 0.22;
    vec3 ambient =
        ambientStrength * lightColor;

    //diffuse component
    float diffuseFactor =
        max(dot(normal, lightDirection), 0.0);

    vec3 diffuse =
        diffuseFactor * lightColor;

    // Phong specular component
    vec3 reflectedDirection =
        reflect(-lightDirection, normal);

    const float shininess = 32.0;

    float specularFactor =
        pow(
            max(
                dot(viewDirection, reflectedDirection),
                0.0),
            shininess);

    const float specularStrength = 0.25;

    vec3 specular =
        specularStrength *
        specularFactor *
        lightColor;

    vec3 finalColor =
        (ambient + diffuse) * fragColor +specular;

    outColor = vec4(finalColor, 1.0);
}