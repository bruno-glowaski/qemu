project(
    'ipc-producer',
    'c',
    default_options: [
        'c_std=c23',
        'optimization=2'
    ]
)

add_project_arguments(
    '-D_GNU_SOURCE',
    language: 'c'
)

executable('ipc-producer', 'main.c')
