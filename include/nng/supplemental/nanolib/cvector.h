
#ifndef CVECTOR_H_
#define CVECTOR_H_

#include <assert.h> /* for assert */
#include <stdint.h>
#include <stdlib.h> /* for malloc/realloc/free */
#include <string.h>

/**
 * @brief cvector_vector_type - The vector type used in this library
 */
#define cvector(type) type *
/**
 * @brief cvector_set_capacity - For internal use, sets the capacity variable
 * of the vector
 * @param vec - the vector
 * @param size - the new capacity to set
 * @return void
 */
#define cvector_set_capacity(vec, size)                  \
	do {                                             \
		if (vec) {                               \
			((size_t *) (vec))[-1] = (size); \
		}                                        \
	} while (0)

/**
 * @brief cvector_set_size - For internal use, sets the size variable of the
 * vector
 * @param vec - the vector
 * @param size - the new capacity to set
 * @return void
 */
#define cvector_set_size(vec, size)                      \
	do {                                             \
		if (vec) {                               \
			((size_t *) (vec))[-2] = (size); \
		}                                        \
	} while (0)

/**
 * @brief cvector_capacity - gets the current capacity of the vector
 * @param vec - the vector
 * @return the capacity as a size_t
 */
#define cvector_capacity(vec) ((vec) ? ((size_t *) (vec))[-1] : (size_t) 0)

/**
 * @brief cvector_size - gets the current size of the vector
 * @param vec - the vector
 * @return the size as a size_t
 */
#define cvector_size(vec) ((vec) ? ((size_t *) (vec))[-2] : (size_t) 0)

/**
 * @brief cvector_empty - returns non-zero if the vector is empty
 * @param vec - the vector
 * @return non-zero if empty, zero if non-empty
 */
#define cvector_empty(vec) (cvector_size(vec) == 0)

// Fallible insertion for callers that must be able to roll back. The value
// must be outside the vector. On failure the original vector is unchanged.
static inline void *
cvector_try_insert(void *vec, size_t pos, const void *value, size_t width)
{
	size_t len = cvector_size(vec);
	size_t cap = cvector_capacity(vec);
	if (pos > len || width == 0) {
		return NULL;
	}
	if (len == cap) {
		size_t next = cap == 0 ? 1 : cap * 2;
		if (next < cap || next > (SIZE_MAX - 2 * sizeof(size_t)) / width) {
			return NULL;
		}
		size_t *base = vec ? (size_t *) vec - 2 : NULL;
		base = (size_t *) realloc(base, 2 * sizeof(size_t) + next * width);
		if (base == NULL) {
			return NULL;
		}
		vec = base + 2;
		cvector_set_capacity(vec, next);
	}
	char *slot = (char *) vec + pos * width;
	if (pos != len) {
		memmove(slot + width, slot, (len - pos) * width);
	}
	memcpy(slot, value, width);
	cvector_set_size(vec, len + 1);
	return vec;
}

/**
 * @brief cvector_grow - For internal use, ensures that the vector is at least
 * <count> elements big
 * @param vec - the vector
 * @param count - the new capacity to set
 * @return void
 */
#define cvector_grow(vec, count)                                     \
	do {                                                         \
		const size_t cv_sz =                                 \
		    (count) * sizeof(*(vec)) + (sizeof(size_t) * 2); \
		if (!(vec)) {                                        \
			size_t *cv_p = malloc(cv_sz);                \
			assert(cv_p);                                \
			(vec) = (void *) (&cv_p[2]);                 \
			cvector_set_capacity((vec), (count));        \
			cvector_set_size((vec), 0);                  \
		} else {                                             \
			size_t *cv_p1 = &((size_t *) (vec))[-2];     \
			size_t *cv_p2 = realloc(cv_p1, (cv_sz));     \
			assert(cv_p2);                               \
			(vec) = (void *) (&cv_p2[2]);                \
			cvector_set_capacity((vec), (count));        \
		}                                                    \
	} while (0)

/**
 * @brief cvector_pop_back - removes the last element from the vector
 * @param vec - the vector
 * @return void
 */
#define cvector_pop_back(vec)                                   \
	do {                                                    \
		cvector_set_size((vec), cvector_size(vec) - 1); \
	} while (0)

/**
 * @brief cvector_erase - removes the element at index i from the vector
 * @param vec - the vector
 * @param i - index of element to remove
 * @return void
 */
#define cvector_erase(vec, i)                                          \
	do {                                                           \
		if (vec) {                                             \
			const size_t cv_sz = cvector_size(vec);        \
			if ((i) < cv_sz) {                             \
				cvector_set_size((vec), cv_sz - 1);    \
				size_t cv_x;                           \
				for (cv_x = (i); cv_x < (cv_sz - 1);   \
				     ++cv_x) {                         \
					(vec)[cv_x] = (vec)[cv_x + 1]; \
				}                                      \
			}                                              \
		}                                                      \
	} while (0)

/**
 * @brief cvector_free - frees all memory associated with the vector
 * @param vec - the vector
 * @return void
 */
#define cvector_free(vec)                                     \
	do {                                                  \
		if (vec) {                                    \
			size_t *p1 = &((size_t *) (vec))[-2]; \
			free(p1);                             \
		}                                             \
	} while (0)

/**
 * @brief cvector_begin - returns an iterator to first element of the vector
 * @param vec - the vector
 * @return a pointer to the first element (or NULL)
 */
#define cvector_begin(vec) (vec)

/**
 * @brief cvector_end - returns an iterator to one past the last element of the
 * vector
 * @param vec - the vector
 * @return a pointer to one past the last element (or NULL)
 */
#define cvector_end(vec) ((vec) ? &((vec)[cvector_size(vec)]) : NULL)

#ifdef CVECTOR_LOGARITHMIC_GROWTH

/**
 * @brief cvector_push_back - adds an element to the end of the vector
 * @param vec - the vector
 * @param value - the value to add
 * @return void
 */
#define cvector_push_back(vec, value)                                  \
	do {                                                           \
		__typeof__(*(vec)) cv_val = (value);                   \
		size_t cv_cap = cvector_capacity(vec);                 \
		if (cv_cap <= cvector_size(vec)) {                     \
			cvector_grow(                                  \
			    (vec), !cv_cap ? cv_cap + 1 : cv_cap * 2); \
		}                                                      \
		(vec)[cvector_size(vec)] = cv_val;                     \
		cvector_set_size((vec), cvector_size(vec) + 1);        \
	} while (0)

#else

/**
 * @brief cvector_push_back - adds an element to the end of the vector
 * @param vec - the vector
 * @param value - the value to add
 * @return void
 */
#define cvector_push_back(vec, value)                           \
	do {                                                    \
		__typeof__(*(vec)) cv_val = (value);            \
		size_t cv_cap = cvector_capacity(vec);          \
		if (cv_cap <= cvector_size(vec)) {              \
			cvector_grow((vec), cv_cap + 1);        \
		}                                               \
		(vec)[cvector_size(vec)] = cv_val;              \
		cvector_set_size((vec), cvector_size(vec) + 1); \
	} while (0)

#endif /* CVECTOR_LOGARITHMIC_GROWTH */

/**
 * @brief cvector_insert - insert the element at index i to the vector
 * @param vec - the vector
 * @param i - index of element to insert
 * @param value - value to insert
 * @return void
 */
#define cvector_insert(vec, i, value)                                      \
	do {                                                               \
		if (cvector_empty(vec)) {                                  \
			cvector_push_back(vec, value);                     \
		} else {                                                   \
			size_t cv_cap = cvector_capacity(vec);             \
			if (cv_cap <= cvector_size(vec)) {                 \
				cvector_grow((vec),                        \
				    !cv_cap ? cv_cap + 1 : cv_cap * 2);    \
			}                                                  \
			const size_t cv_sz = cvector_size(vec);            \
			if ((i) <= cv_sz) {                                \
				cvector_set_size((vec), cv_sz + 1);        \
				size_t cv_x;                               \
				for (cv_x = (cv_sz); cv_x > (i); cv_x--) { \
					(vec)[cv_x] = (vec)[cv_x - 1];     \
				}                                          \
				vec[i] = (value);                          \
			}                                                  \
		}                                                          \
	} while (0)


/**
 * @brief cvector_copy - copy a vector
 * @param from - the original vector
 * @param to - destination to which the function copy to
 * @return void
 */
#define cvector_copy(from, to)                                    \
	do {                                                      \
		for (size_t i = 0; i < cvector_size(from); i++) { \
			cvector_push_back(to, from[i]);           \
		}                                                 \
	} while (0)

#endif /* CVECTOR_H_ */
