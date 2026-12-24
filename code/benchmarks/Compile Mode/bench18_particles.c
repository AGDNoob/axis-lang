/* Benchmark 18: Particles
   Tests: fields in fields in an array, reading and writing nested members
   200000 steps for 100 particles in a box */
#include <stdint.h>
#include <stdio.h>

typedef struct { int32_t x, y, z; } Vec3;
typedef struct { Vec3 position, speed; int32_t hits; } Particle;

int main(void) {
    Particle p[100];
    Vec3 gravity = {0, -1, 0};
    for (int32_t i = 0; i < 100; i++) {
        p[i].position.x = i * 97;
        p[i].position.y = 5000 + i * 31;
        p[i].position.z = i * 53;
        p[i].speed.x = i % 13 - 6;
        p[i].speed.y = i % 7;
        p[i].speed.z = i % 17 - 8;
        p[i].hits = 0;
    }
    for (int32_t step = 0; step < 200000; step++) {
        for (int32_t i = 0; i < 100; i++) {
            p[i].speed.x = p[i].speed.x + gravity.x;
            p[i].speed.y = p[i].speed.y + gravity.y;
            p[i].speed.z = p[i].speed.z + gravity.z;
            p[i].position.x = p[i].position.x + p[i].speed.x;
            p[i].position.y = p[i].position.y + p[i].speed.y;
            p[i].position.z = p[i].position.z + p[i].speed.z;
            if (p[i].position.y < 0) {
                p[i].position.y = 0 - p[i].position.y;
                p[i].speed.y = 0 - p[i].speed.y;
                p[i].hits = p[i].hits + 1;
            }
            if (p[i].position.x < 0 || p[i].position.x > 10000)
                p[i].speed.x = 0 - p[i].speed.x;
            if (p[i].position.z < 0 || p[i].position.z > 10000)
                p[i].speed.z = 0 - p[i].speed.z;
        }
    }
    uint32_t check = 0;
    for (int32_t i = 0; i < 100; i++)
        check = check * 31 + (uint32_t)(p[i].position.x + p[i].position.y * 3
                                        + p[i].position.z * 7 + p[i].hits);
    printf("%d\n", (int32_t)check);
    return 0;
}
