#pragma once

#include <optional>

class EditorUI;

// Grille réellement affichée par Good Grid (utilisée notamment par Tinker :
// taille X/Y personnalisée + décalage). Valeurs en unités GD, l'origine de la
// grille étant le point (0, 0) du niveau.
struct ExternalGridInfo {
    float sizeX = 30.0f;
    float sizeY = 30.0f;
    float offsetX = 0.0f;
    float offsetY = 0.0f;
};

// Renvoie std::nullopt si Good Grid n'est pas chargé, ou s'il n'impose aucune
// taille de grille personnalisée (grille native de GD dans ce cas).
// Le code qui dépend de Good Grid est isolé dans GridInfo.cpp.
std::optional<ExternalGridInfo> getExternalGridInfo(EditorUI* editor);
