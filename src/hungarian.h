/* Assignment problem: given an n x m cost matrix (riders x drivers), pick
 * at most one driver per rider so the total cost (pickup time) is minimal.
 * Hungarian method, O(n^2 m) for n <= m; the matrix is transposed when
 * there are more riders than drivers. */
#ifndef HUNGARIAN_H
#define HUNGARIAN_H

/* cost is row-major n*m. assign[i] = column for row i, or -1.
 * Entries >= INF_COST are treated as "not allowed". */
#define INF_COST 1e9
void hungarian(const double *cost, int n, int m, int *assign);

/* Greedy approximation: sort all allowed pairs, take the cheapest pair
 * whose rider and driver are both still free. O(P log P). */
void greedy_assign(const double *cost, int n, int m, int *assign);

#endif
