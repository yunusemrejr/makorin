# Sizing code

Priority: Keep functions focused, names specific and modules cohesive. Split at responsibility boundaries, never to game a limit.

Use the project's conventions. As review signals, aim for focused functions around 10–40 lines and modules around 100–300. Revisit functions above 60 lines, deep nesting and modules approaching 500 lines. Split at a responsibility, interface or test boundary. Keep cohesive algorithms together. Avoid both giant entry points and a file for every helper.
